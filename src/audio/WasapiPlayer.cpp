#include "audio/WasapiPlayer.h"
#include "core/Logger.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace nyandesk {

WasapiPlayer::~WasapiPlayer() {
    stop();
}

bool WasapiPlayer::start() {
    if (m_running.load()) {
        return true;
    }
    m_running.store(true);
    m_thread = std::thread(&WasapiPlayer::renderLoop, this);
    return true;
}

void WasapiPlayer::stop() {
    m_running.store(false);
    if (m_thread.joinable()) {
        m_thread.join();
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_queue.clear();
}

void WasapiPlayer::pushSamples(const int16_t* interleavedStereo, size_t frames) {
    if (!m_running.load() || !interleavedStereo || frames == 0) {
        return;
    }
    const size_t sampleCount = frames * kChannels;
    constexpr size_t kMaxBufferedSamples = kSampleRate * kChannels / 5; // 200ms max jitter buffer

    std::lock_guard<std::mutex> lock(m_mutex);
    m_queue.insert(m_queue.end(), interleavedStereo, interleavedStereo + sampleCount);
    if (m_queue.size() > kMaxBufferedSamples) {
        const size_t toDrop = m_queue.size() - (kMaxBufferedSamples / 2);
        const size_t alignedDrop = (toDrop / kChannels) * kChannels;
        m_queue.erase(m_queue.begin(), m_queue.begin() + static_cast<ptrdiff_t>(alignedDrop));
    }
}

void WasapiPlayer::setVolume(float volume01) {
    m_volume.store(std::clamp(volume01, 0.0f, 1.0f));
}

void WasapiPlayer::setMuted(bool muted) {
    m_muted.store(muted);
}

void WasapiPlayer::renderLoop() {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInitialized = SUCCEEDED(hrCom);
    auto cleanupCom = [&]() {
        if (comInitialized) {
            CoUninitialize();
        }
    };

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
        cleanupCom();
        return;
    }

    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device))) {
        cleanupCom();
        return;
    }

    ComPtr<IAudioClient> audioClient;
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.GetAddressOf())))) {
        cleanupCom();
        return;
    }

    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = kChannels;
    wf.nSamplesPerSec = kSampleRate;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = wf.nChannels * (wf.wBitsPerSample / 8);
    wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;

    const REFERENCE_TIME bufferDuration = 800000; // 80ms
    const DWORD streamFlags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    HRESULT hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags, bufferDuration, 0, &wf, nullptr);
    if (FAILED(hr)) {
        NYAN_LOG_WARN("Audio", QStringLiteral("WASAPI Player Initialize failed: 0x%1")
                                   .arg(static_cast<uint32_t>(hr), 8, 16, QLatin1Char('0')));
        cleanupCom();
        return;
    }

    UINT32 bufferFrames = 0;
    audioClient->GetBufferSize(&bufferFrames);

    ComPtr<IAudioRenderClient> renderClient;
    if (FAILED(audioClient->GetService(IID_PPV_ARGS(&renderClient)))) {
        cleanupCom();
        return;
    }

    if (FAILED(audioClient->Start())) {
        cleanupCom();
        return;
    }

    while (m_running.load()) {
        UINT32 padding = 0;
        if (FAILED(audioClient->GetCurrentPadding(&padding))) {
            break;
        }
        const UINT32 availFrames = bufferFrames > padding ? (bufferFrames - padding) : 0;
        if (availFrames < 240) {
            Sleep(5);
            continue;
        }

        const UINT32 framesToWrite = std::min<UINT32>(availFrames, 960);
        BYTE* dstBuf = nullptr;
        if (FAILED(renderClient->GetBuffer(framesToWrite, &dstBuf))) {
            Sleep(5);
            continue;
        }

        auto* outSamples = reinterpret_cast<int16_t*>(dstBuf);
        const size_t neededSamples = static_cast<size_t>(framesToWrite) * kChannels;
        const bool muted = m_muted.load();
        const float vol = m_volume.load();

        size_t copied = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            copied = std::min(neededSamples, m_queue.size());
            for (size_t i = 0; i < copied; ++i) {
                const int16_t s = m_queue.front();
                m_queue.pop_front();
                if (muted) {
                    outSamples[i] = 0;
                } else {
                    const float scaled = static_cast<float>(s) * vol;
                    outSamples[i] = static_cast<int16_t>(std::clamp(scaled, -32768.0f, 32767.0f));
                }
            }
        }
        if (copied < neededSamples) {
            std::memset(outSamples + copied, 0, (neededSamples - copied) * sizeof(int16_t));
        }

        renderClient->ReleaseBuffer(framesToWrite, 0);
        Sleep(5);
    }

    audioClient->Stop();
    cleanupCom();
}

} // namespace nyandesk
