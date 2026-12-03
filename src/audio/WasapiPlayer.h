#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

namespace nyandesk {

// Low-latency WASAPI audio render player (48kHz stereo S16LE)
class WasapiPlayer {
public:
    static constexpr uint32_t kSampleRate = 48000;
    static constexpr uint8_t kChannels = 2;

    WasapiPlayer() = default;
    ~WasapiPlayer();

    bool start();
    void stop();
    bool isRunning() const { return m_running.load(); }

    void pushSamples(const int16_t* interleavedStereo, size_t frames);
    void setVolume(float volume01);
    float volume() const { return m_volume.load(); }
    void setMuted(bool muted);
    bool isMuted() const { return m_muted.load(); }

private:
    void renderLoop();

    std::atomic<bool> m_running{false};
    std::atomic<float> m_volume{1.0f};
    std::atomic<bool> m_muted{false};

    std::mutex m_mutex;
    std::deque<int16_t> m_queue;
    std::thread m_thread;
};

} // namespace nyandesk
