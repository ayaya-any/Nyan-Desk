#include "audio/WasapiCapture.h"
#include "core/Logger.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <ksmedia.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace nyandesk {

namespace {

int16_t floatToS16(float s) {
    s = std::clamp(s, -1.0f, 1.0f);
    return static_cast<int16_t>(std::lrintf(s * 32767.0f));
}

bool isFloatFormat(const WAVEFORMATEX* wf) {
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        return true;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
    }
    return false;
}

bool isPcm16Format(const WAVEFORMATEX* wf) {
    if (wf->wBitsPerSample != 16) return false;
    if (wf->wFormatTag == WAVE_FORMAT_PCM) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) != 0;
    }
    return false;
}

} // namespace

WasapiCapture::~WasapiCapture() {
    stop();
}

bool WasapiCapture::start(AudioCallback cb) {
    stop();
    m_callback = std::move(cb);
    m_running.store(true);
    m_thread = std::thread(&WasapiCapture::captureLoop, this);
    return true;
}

void WasapiCapture::stop() {
    m_running.store(false);
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

void WasapiCapture::captureLoop() {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInitialized = SUCCEEDED(hrCom);

    auto cleanupCom = [&]() {
        if (comInitialized) {
            CoUninitialize();
        }
    };

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
        NYAN_LOG_WARN("Audio", QStringLiteral("Failed to create MMDeviceEnumerator"));
        cleanupCom();
        return;
    }

    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device))) {
        NYAN_LOG_WARN("Audio", QStringLiteral("No default audio render endpoint found for loopback capture"));
        cleanupCom();
        return;
    }

    ComPtr<IAudioClient> audioClient;
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.GetAddressOf())))) {
        cleanupCom();
        return;
    }

    WAVEFORMATEX* mixFormat = nullptr;
    if (FAILED(audioClient->GetMixFormat(&mixFormat)) || !mixFormat) {
        cleanupCom();
        return;
    }

    const uint32_t srcRate = mixFormat->nSamplesPerSec;
    const uint16_t srcChannels = mixFormat->nChannels;
    const bool srcIsFloat = isFloatFormat(mixFormat);
    const bool srcIsPcm16 = isPcm16Format(mixFormat);

    // 100ms buffer duration (100ns units)
    const REFERENCE_TIME bufferDuration = 1000000;
    HRESULT hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                         AUDCLNT_STREAMFLAGS_LOOPBACK,
                                         bufferDuration,
                                         0,
                                         mixFormat,
                                         nullptr);
    CoTaskMemFree(mixFormat);

    if (FAILED(hr)) {
        NYAN_LOG_WARN("Audio", QStringLiteral("IAudioClient::Initialize(LOOPBACK) failed: 0x%1")
                                   .arg(static_cast<uint32_t>(hr), 8, 16, QLatin1Char('0')));
        cleanupCom();
        return;
    }

    ComPtr<IAudioCaptureClient> captureClient;
    if (FAILED(audioClient->GetService(IID_PPV_ARGS(&captureClient)))) {
        cleanupCom();
        return;
    }

    if (FAILED(audioClient->Start())) {
        cleanupCom();
        return;
    }

    NYAN_LOG_INFO("Audio", QStringLiteral("WASAPI Loopback started (%1 Hz, %2 ch, %3)")
                               .arg(srcRate)
                               .arg(srcChannels)
                               .arg(srcIsFloat ? QStringLiteral("Float32") : QStringLiteral("PCM16")));

    std::vector<int16_t> outAccum;
    outAccum.reserve(kFrameSamplesPerChannel * kTargetChannels * 4);
    std::vector<float> stereoSrc;
    double resamplePos = 0.0;
    const double step = static_cast<double>(srcRate) / static_cast<double>(kTargetSampleRate);
    int silentFrameStreak = 0;

    while (m_running.load()) {
        UINT32 packetFrames = 0;
        hr = captureClient->GetNextPacketSize(&packetFrames);
        if (FAILED(hr)) {
            break;
        }
        if (packetFrames == 0) {
            Sleep(5);
            continue;
        }

        while (packetFrames > 0 && m_running.load()) {
            BYTE* data = nullptr;
            UINT32 numFrames = 0;
            DWORD flags = 0;
            hr = captureClient->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr);
            if (FAILED(hr)) {
                break;
            }

            if (numFrames > 0) {
                const bool isSilent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                if (isSilent) {
                    ++silentFrameStreak;
                } else {
                    silentFrameStreak = 0;
                }

                // Skip transmitting long pure silence to save bandwidth (keep first 3 frames for smooth tail)
                if (!isSilent || silentFrameStreak <= 3) {
                    stereoSrc.resize(static_cast<size_t>(numFrames) * 2);
                    if (isSilent || (!srcIsFloat && !srcIsPcm16)) {
                        std::fill(stereoSrc.begin(), stereoSrc.end(), 0.0f);
                    } else if (srcIsFloat) {
                        const auto* f = reinterpret_cast<const float*>(data);
                        for (UINT32 i = 0; i < numFrames; ++i) {
                            const float l = f[i * srcChannels + 0];
                            const float r = srcChannels > 1 ? f[i * srcChannels + 1] : l;
                            stereoSrc[i * 2 + 0] = l;
                            stereoSrc[i * 2 + 1] = r;
                        }
                    } else if (srcIsPcm16) {
                        const auto* p = reinterpret_cast<const int16_t*>(data);
                        for (UINT32 i = 0; i < numFrames; ++i) {
                            const float l = static_cast<float>(p[i * srcChannels + 0]) / 32768.0f;
                            const float r = srcChannels > 1 ? static_cast<float>(p[i * srcChannels + 1]) / 32768.0f : l;
                            stereoSrc[i * 2 + 0] = l;
                            stereoSrc[i * 2 + 1] = r;
                        }
                    }

                    if (srcRate == kTargetSampleRate) {
                        for (UINT32 i = 0; i < numFrames; ++i) {
                            outAccum.push_back(floatToS16(stereoSrc[i * 2 + 0]));
                            outAccum.push_back(floatToS16(stereoSrc[i * 2 + 1]));
                        }
                    } else {
                        while (resamplePos < static_cast<double>(numFrames)) {
                            const size_t idx0 = static_cast<size_t>(resamplePos);
                            const size_t idx1 = std::min(idx0 + 1, static_cast<size_t>(numFrames - 1));
                            const float frac = static_cast<float>(resamplePos - static_cast<double>(idx0));
                            const float l = stereoSrc[idx0 * 2 + 0] * (1.0f - frac) + stereoSrc[idx1 * 2 + 0] * frac;
                            const float r = stereoSrc[idx0 * 2 + 1] * (1.0f - frac) + stereoSrc[idx1 * 2 + 1] * frac;
                            outAccum.push_back(floatToS16(l));
                            outAccum.push_back(floatToS16(r));
                            resamplePos += step;
                        }
                        resamplePos -= static_cast<double>(numFrames);
                    }

                    const size_t chunkSamples = kFrameSamplesPerChannel * kTargetChannels;
                    while (outAccum.size() >= chunkSamples) {
                        if (m_callback) {
                            m_callback(outAccum.data(), kFrameSamplesPerChannel);
                        }
                        outAccum.erase(outAccum.begin(), outAccum.begin() + static_cast<ptrdiff_t>(chunkSamples));
                    }
                }
            }

            captureClient->ReleaseBuffer(numFrames);
            if (FAILED(captureClient->GetNextPacketSize(&packetFrames))) {
                packetFrames = 0;
            }
        }
    }

    audioClient->Stop();
    cleanupCom();
}

} // namespace nyandesk
