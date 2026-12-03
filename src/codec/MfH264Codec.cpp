#include "codec/MfH264Codec.h"
#include "core/Logger.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mftransform.h>
#include <codecapi.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace nyandesk {

namespace {

class MediaFoundationRuntime {
public:
    static bool ensureInitialized() {
        static std::once_flag flag;
        static bool ok = false;
        std::call_once(flag, []() {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            ok = SUCCEEDED(MFStartup(MF_VERSION));
        });
        return ok;
    }
};

inline uint8_t clampByte(int v) {
    return static_cast<uint8_t>(std::clamp(v, 0, 255));
}

bool containsH264KeyFrameNal(const QByteArray& annexB) {
    const auto* data = reinterpret_cast<const uint8_t*>(annexB.constData());
    const qsizetype n = annexB.size();
    for (qsizetype i = 0; i + 4 < n; ++i) {
        if (data[i] == 0 && data[i + 1] == 0) {
            qsizetype nalPos = -1;
            if (data[i + 2] == 1) {
                nalPos = i + 3;
            } else if (data[i + 2] == 0 && data[i + 3] == 1 && i + 4 < n) {
                nalPos = i + 4;
            }
            if (nalPos >= 0 && nalPos < n) {
                const uint8_t nalType = data[nalPos] & 0x1F;
                if (nalType == 5 || nalType == 7) { // IDR slice or SPS
                    return true;
                }
            }
        }
    }
    return false;
}

} // namespace

void bgraToNv12(const uint8_t* bgra, int bgraStride, int width, int height, uint8_t* nv12Out, int nv12Stride) {
    uint8_t* yPlane = nv12Out;
    uint8_t* uvPlane = nv12Out + static_cast<size_t>(nv12Stride) * static_cast<size_t>(height);

    // BT.601 studio swing YUV conversion (matches Media Foundation default NV12)
    for (int y = 0; y < height; ++y) {
        const uint8_t* row = bgra + static_cast<size_t>(y) * bgraStride;
        uint8_t* yDst = yPlane + static_cast<size_t>(y) * nv12Stride;
        for (int x = 0; x < width; ++x) {
            const int b = row[x * 4 + 0];
            const int g = row[x * 4 + 1];
            const int r = row[x * 4 + 2];
            const int Y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
            yDst[x] = clampByte(Y);
        }
    }

    for (int y = 0; y < height; y += 2) {
        const uint8_t* row0 = bgra + static_cast<size_t>(y) * bgraStride;
        const uint8_t* row1 = bgra + static_cast<size_t>(std::min(y + 1, height - 1)) * bgraStride;
        uint8_t* uvDst = uvPlane + static_cast<size_t>(y / 2) * nv12Stride;

        for (int x = 0; x < width; x += 2) {
            const int x1 = std::min(x + 1, width - 1);
            const int b = (row0[x * 4 + 0] + row0[x1 * 4 + 0] + row1[x * 4 + 0] + row1[x1 * 4 + 0] + 2) >> 2;
            const int g = (row0[x * 4 + 1] + row0[x1 * 4 + 1] + row1[x * 4 + 1] + row1[x1 * 4 + 1] + 2) >> 2;
            const int r = (row0[x * 4 + 2] + row0[x1 * 4 + 2] + row1[x * 4 + 2] + row1[x1 * 4 + 2] + 2) >> 2;

            const int U = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
            const int V = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
            uvDst[x + 0] = clampByte(U);
            uvDst[x + 1] = clampByte(V);
        }
    }
}

void nv12ToBgra(const uint8_t* nv12, int nv12Stride, int planeHeight, int width, int height, uint8_t* bgraOut, int bgraStride) {
    const uint8_t* yPlane = nv12;
    const uint8_t* uvPlane = nv12 + static_cast<size_t>(nv12Stride) * static_cast<size_t>(planeHeight);

    for (int y = 0; y < height; ++y) {
        const uint8_t* yRow = yPlane + static_cast<size_t>(y) * nv12Stride;
        const uint8_t* uvRow = uvPlane + static_cast<size_t>(y / 2) * nv12Stride;
        uint8_t* dst = bgraOut + static_cast<size_t>(y) * bgraStride;

        for (int x = 0; x < width; ++x) {
            const int c = static_cast<int>(yRow[x]) - 16;
            const int d = static_cast<int>(uvRow[(x & ~1) + 0]) - 128;
            const int e = static_cast<int>(uvRow[(x & ~1) + 1]) - 128;

            const int r = (298 * c + 409 * e + 128) >> 8;
            const int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            const int b = (298 * c + 516 * d + 128) >> 8;

            dst[x * 4 + 0] = clampByte(b);
            dst[x * 4 + 1] = clampByte(g);
            dst[x * 4 + 2] = clampByte(r);
            dst[x * 4 + 3] = 255;
        }
    }
}

// ---------------- MfH264Encoder ----------------

struct MfH264Encoder::Impl {
    ComPtr<IMFTransform> mft;
    ComPtr<ICodecAPI> codecApi;
    int width = 0;
    int height = 0;
    int fps = 30;
    QualityPreset quality = QualityPreset::Balanced;
    uint32_t baseBitrate = 4'000'000;
    uint32_t appliedBitrate = 4'000'000;
    float abrScale = 1.0f;
    uint64_t sampleIndex = 0;
    bool outputProvidesSamples = false;
    DWORD outputBufSize = 0;
    std::vector<uint8_t> nv12Buf;
    bool initialized = false;

    void shutdown() {
        if (mft) {
            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        }
        codecApi.Reset();
        mft.Reset();
        initialized = false;
        sampleIndex = 0;
    }
};

MfH264Encoder::MfH264Encoder() : m_impl(std::make_unique<Impl>()) {}
MfH264Encoder::~MfH264Encoder() {
    m_impl->shutdown();
}

bool MfH264Encoder::configure(int width, int height, int fps, QualityPreset quality) {
    if (!MediaFoundationRuntime::ensureInitialized()) {
        return false;
    }

    // H.264 NV12 requires even dimensions
    const int encW = width & ~1;
    const int encH = height & ~1;
    if (encW < 64 || encH < 64) {
        return false;
    }
    fps = std::clamp(fps, 10, 60);

    if (m_impl->initialized && m_impl->width == encW && m_impl->height == encH &&
        m_impl->fps == fps && m_impl->quality == quality) {
        return true;
    }

    m_impl->shutdown();

    HRESULT hr = CoCreateInstance(CLSID_CMSH264EncoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_impl->mft));
    if (FAILED(hr) || !m_impl->mft) {
        NYAN_LOG_WARN("H264", QStringLiteral("Failed to create CLSID_CMSH264EncoderMFT: 0x%1")
                                  .arg(static_cast<uint32_t>(hr), 8, 16, QLatin1Char('0')));
        return false;
    }

    const uint32_t bitrate = h264BitrateForPreset(quality, encW, encH, fps);

    // Configure Low Latency & GOP via ICodecAPI BEFORE setting media types so CMSH264EncoderMFT disables lookahead buffering
    {
        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(m_impl->mft->GetAttributes(&attrs)) && attrs) {
            attrs->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
        }
    }
    if (SUCCEEDED(m_impl->mft.As(&m_impl->codecApi)) && m_impl->codecApi) {
        VARIANT var{};
        var.vt = VT_BOOL;
        var.boolVal = VARIANT_TRUE;
        m_impl->codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &var);

        var.vt = VT_UI4;
        var.ulVal = eAVEncCommonRateControlMode_UnconstrainedVBR;
        m_impl->codecApi->SetValue(&CODECAPI_AVEncCommonRateControlMode, &var);

        var.vt = VT_UI4;
        var.ulVal = static_cast<ULONG>(fps * 2);
        m_impl->codecApi->SetValue(&CODECAPI_AVEncMPVGOPSize, &var);

        var.vt = VT_UI4;
        var.ulVal = 0; // Zero B-frames for minimal latency
        m_impl->codecApi->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &var);

        var.vt = VT_UI4;
        var.ulVal = bitrate;
        m_impl->codecApi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &var);
    }

    // 1. Configure Output Type (H.264 Annex-B)
    ComPtr<IMFMediaType> outType;
    MFCreateMediaType(&outType);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    outType->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
    outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
    MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(encW), static_cast<UINT32>(encH));
    MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(fps), 1);
    MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    hr = m_impl->mft->SetOutputType(0, outType.Get(), 0);
    if (FAILED(hr)) {
        // Retry with Base profile if Main profile was rejected
        outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base);
        hr = m_impl->mft->SetOutputType(0, outType.Get(), 0);
        if (FAILED(hr)) {
            NYAN_LOG_WARN("H264", QStringLiteral("Encoder SetOutputType failed: 0x%1")
                                      .arg(static_cast<uint32_t>(hr), 8, 16, QLatin1Char('0')));
            m_impl->shutdown();
            return false;
        }
    }

    // 2. Configure Input Type (NV12)
    ComPtr<IMFMediaType> inType;
    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    inType->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(encW));
    MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(encW), static_cast<UINT32>(encH));
    MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(fps), 1);
    MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    hr = m_impl->mft->SetInputType(0, inType.Get(), 0);
    if (FAILED(hr)) {
        NYAN_LOG_WARN("H264", QStringLiteral("Encoder SetInputType(NV12) failed: 0x%1")
                                  .arg(static_cast<uint32_t>(hr), 8, 16, QLatin1Char('0')));
        m_impl->shutdown();
        return false;
    }

    MFT_OUTPUT_STREAM_INFO outInfo{};
    m_impl->mft->GetOutputStreamInfo(0, &outInfo);
    m_impl->outputProvidesSamples = (outInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
    m_impl->outputBufSize = std::max<DWORD>(outInfo.cbSize, static_cast<DWORD>(encW * encH));

    m_impl->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    m_impl->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    m_impl->width = encW;
    m_impl->height = encH;
    m_impl->fps = fps;
    m_impl->quality = quality;
    m_impl->baseBitrate = bitrate;
    m_impl->appliedBitrate = bitrate;
    m_impl->abrScale = 1.0f;
    m_impl->sampleIndex = 0;
    m_impl->nv12Buf.resize(static_cast<size_t>(encW) * static_cast<size_t>(encH) * 3 / 2);
    m_impl->initialized = true;
    NYAN_LOG_INFO("H264", QStringLiteral("MF H.264 Encoder ready (%1x%2 @ %3 FPS, %4 kbps)")
                              .arg(encW)
                              .arg(encH)
                              .arg(fps)
                              .arg(bitrate / 1000));
    return true;
}

void MfH264Encoder::setDynamicBitrateScale(float scale01) {
    const float clamped = std::clamp(scale01, 0.25f, 1.0f);
    m_impl->abrScale = clamped;
    if (!m_impl->initialized || !m_impl->codecApi) {
        return;
    }
    const uint32_t target = std::max<uint32_t>(300'000u, static_cast<uint32_t>(m_impl->baseBitrate * clamped));
    if (std::abs(static_cast<int64_t>(target) - static_cast<int64_t>(m_impl->appliedBitrate)) >= 120'000) {
        VARIANT var{};
        var.vt = VT_UI4;
        var.ulVal = target;
        if (SUCCEEDED(m_impl->codecApi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &var))) {
            m_impl->appliedBitrate = target;
        }
    }
}

void MfH264Encoder::reset() {
    m_impl->shutdown();
}

bool MfH264Encoder::encode(const CapturedFrame& frame, bool forceKeyFrame, EncodedVideoPacket& outPacket) {
    const int encW = frame.width & ~1;
    const int encH = frame.height & ~1;
    if (encW < 64 || encH < 64) {
        return false;
    }

    if (!m_impl->initialized || m_impl->width != encW || m_impl->height != encH) {
        if (!configure(encW, encH, m_impl->fps, m_impl->quality)) {
            return false;
        }
    }

    if ((forceKeyFrame || m_impl->sampleIndex == 0) && m_impl->codecApi) {
        VARIANT var{};
        var.vt = VT_UI4;
        var.ulVal = 1;
        m_impl->codecApi->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &var);
    }

    bgraToNv12(frame.bgra.data(), frame.stride, encW, encH, m_impl->nv12Buf.data(), encW);

    ComPtr<IMFMediaBuffer> inBuf;
    const DWORD nv12Size = static_cast<DWORD>(m_impl->nv12Buf.size());
    if (FAILED(MFCreateMemoryBuffer(nv12Size, &inBuf))) {
        return false;
    }

    BYTE* dst = nullptr;
    if (FAILED(inBuf->Lock(&dst, nullptr, nullptr))) {
        return false;
    }
    std::memcpy(dst, m_impl->nv12Buf.data(), nv12Size);
    inBuf->Unlock();
    inBuf->SetCurrentLength(nv12Size);

    ComPtr<IMFSample> inSample;
    if (FAILED(MFCreateSample(&inSample))) {
        return false;
    }
    inSample->AddBuffer(inBuf.Get());
    const LONGLONG frameDuration = 10'000'000LL / std::max(1, m_impl->fps);
    inSample->SetSampleTime(static_cast<LONGLONG>(m_impl->sampleIndex) * frameDuration);
    inSample->SetSampleDuration(frameDuration);
    ++m_impl->sampleIndex;

    HRESULT hr = m_impl->mft->ProcessInput(0, inSample.Get(), 0);
    if (FAILED(hr)) {
        NYAN_LOG_WARN("H264", QStringLiteral("Encoder ProcessInput failed: 0x%1").arg(static_cast<uint32_t>(hr), 8, 16, QLatin1Char('0')));
        return false;
    }

    QByteArray encoded;
    bool isKey = false;

    for (int attempt = 0; attempt < 8; ++attempt) {
        MFT_OUTPUT_DATA_BUFFER outData{};
        ComPtr<IMFSample> allocatedSample;
        if (!m_impl->outputProvidesSamples) {
            if (FAILED(MFCreateSample(&allocatedSample))) {
                break;
            }
            ComPtr<IMFMediaBuffer> outBuf;
            if (FAILED(MFCreateMemoryBuffer(m_impl->outputBufSize, &outBuf))) {
                break;
            }
            allocatedSample->AddBuffer(outBuf.Get());
            outData.pSample = allocatedSample.Get();
        }

        DWORD status = 0;
        hr = m_impl->mft->ProcessOutput(0, 1, &outData, &status);
        if (outData.pEvents) {
            outData.pEvents->Release();
            outData.pEvents = nullptr;
        }

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            break;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> newType;
            if (SUCCEEDED(m_impl->mft->GetOutputAvailableType(0, 0, &newType))) {
                m_impl->mft->SetOutputType(0, newType.Get(), 0);
            }
            continue;
        }
        if (FAILED(hr)) {
            NYAN_LOG_WARN("H264", QStringLiteral("Decoder ProcessOutput failed: 0x%1").arg(static_cast<uint32_t>(hr), 8, 16, QLatin1Char('0')));
            break;
        }

        if (outData.pSample) {
            UINT32 cleanPoint = 0;
            if (SUCCEEDED(outData.pSample->GetUINT32(MFSampleExtension_CleanPoint, &cleanPoint)) && cleanPoint != 0) {
                isKey = true;
            }

            ComPtr<IMFMediaBuffer> outBuf;
            if (SUCCEEDED(outData.pSample->ConvertToContiguousBuffer(&outBuf)) && outBuf) {
                BYTE* ptr = nullptr;
                DWORD len = 0;
                if (SUCCEEDED(outBuf->Lock(&ptr, nullptr, &len)) && ptr && len > 0) {
                    encoded.append(reinterpret_cast<const char*>(ptr), static_cast<qsizetype>(len));
                    outBuf->Unlock();
                }
            }

            if (m_impl->outputProvidesSamples) {
                outData.pSample->Release();
            }
        }
    }

    if (encoded.isEmpty()) {
        return false;
    }

    if (!isKey) {
        isKey = containsH264KeyFrameNal(encoded);
    }

    outPacket.codec = VideoCodecType::H264;
    outPacket.width = encW;
    outPacket.height = encH;
    outPacket.isKeyFrame = isKey;
    outPacket.payload = std::move(encoded);
    return true;
}

// ---------------- MfH264Decoder ----------------

struct MfH264Decoder::Impl {
    ComPtr<IMFTransform> mft;
    int width = 0;
    int height = 0;
    int outputWidth = 0;
    int outputHeight = 0;
    int outputStride = 0;
    int outputPlaneHeight = 0;
    bool outputProvidesSamples = false;
    DWORD outputBufSize = 0;
    uint64_t sampleIndex = 0;
    bool initialized = false;

    void shutdown() {
        if (mft) {
            mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        }
        mft.Reset();
        initialized = false;
        sampleIndex = 0;
    }

    bool configureOutputNv12() {
        for (DWORD idx = 0; ; ++idx) {
            ComPtr<IMFMediaType> type;
            HRESULT hr = mft->GetOutputAvailableType(0, idx, &type);
            if (hr == MF_E_NO_MORE_TYPES || FAILED(hr)) {
                break;
            }
            GUID subType{};
            if (SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &subType)) && subType == MFVideoFormat_NV12) {
                if (SUCCEEDED(mft->SetOutputType(0, type.Get(), 0))) {
                    UINT32 w = 0, h = 0;
                    MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h);
                    outputPlaneHeight = static_cast<int>(h);
                    outputWidth = static_cast<int>(w);
                    outputHeight = static_cast<int>(h);

                    MFVideoArea aperture{};
                    UINT32 blobSize = 0;
                    if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                                reinterpret_cast<UINT8*>(&aperture),
                                                sizeof(aperture),
                                                &blobSize)) &&
                        aperture.Area.cx > 0 && aperture.Area.cy > 0) {
                        outputWidth = aperture.Area.cx;
                        outputHeight = aperture.Area.cy;
                    }

                    UINT32 strideAttr = 0;
                    if (SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &strideAttr)) && static_cast<INT32>(strideAttr) > 0) {
                        outputStride = static_cast<int>(static_cast<INT32>(strideAttr));
                    } else {
                        outputStride = static_cast<int>(w);
                    }

                    MFT_OUTPUT_STREAM_INFO info{};
                    mft->GetOutputStreamInfo(0, &info);
                    outputProvidesSamples = (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
                    outputBufSize = std::max<DWORD>(info.cbSize, static_cast<DWORD>(outputStride * outputPlaneHeight * 3 / 2));
                    return true;
                }
            }
        }
        return false;
    }

    bool init(int w, int h) {
        if (!MediaFoundationRuntime::ensureInitialized()) {
            return false;
        }
        shutdown();

        HRESULT hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft));
        if (FAILED(hr) || !mft) {
            NYAN_LOG_WARN("H264", QStringLiteral("Failed to create CLSID_CMSH264DecoderMFT"));
            return false;
        }

        // Enable low latency decoding via MFT attributes (CODECAPI_AVLowLatencyMode)
        {
            ComPtr<IMFAttributes> attrs;
            if (SUCCEEDED(mft->GetAttributes(&attrs)) && attrs) {
                attrs->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
            }
        }
        ComPtr<ICodecAPI> api;
        if (SUCCEEDED(mft.As(&api)) && api) {
            VARIANT var{};
            var.vt = VT_BOOL;
            var.boolVal = VARIANT_TRUE;
            api->SetValue(&CODECAPI_AVLowLatencyMode, &var);
        }

        ComPtr<IMFMediaType> inType;
        MFCreateMediaType(&inType);
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(w), static_cast<UINT32>(h));

        if (FAILED(hr = mft->SetInputType(0, inType.Get(), 0))) {
            NYAN_LOG_WARN("H264", QStringLiteral("Decoder SetInputType failed: 0x%1").arg(static_cast<uint32_t>(hr), 8, 16, QLatin1Char('0')));
            shutdown();
            return false;
        }

        if (!configureOutputNv12()) {
            NYAN_LOG_WARN("H264", QStringLiteral("Decoder configureOutputNv12 failed"));
            shutdown();
            return false;
        }

        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

        width = w;
        height = h;
        initialized = true;
        return true;
    }
};

MfH264Decoder::MfH264Decoder() : m_impl(std::make_unique<Impl>()) {}
MfH264Decoder::~MfH264Decoder() {
    m_impl->shutdown();
}

void MfH264Decoder::reset() {
    m_impl->shutdown();
}

bool MfH264Decoder::decode(const VideoFrameMsg& frame, QImage& outImage) {
    if (frame.width == 0 || frame.height == 0 || frame.payload.isEmpty()) {
        return false;
    }

    if (!m_impl->initialized || m_impl->width != frame.width || m_impl->height != frame.height) {
        if (!m_impl->init(frame.width, frame.height)) {
            return false;
        }
    }

    ComPtr<IMFMediaBuffer> inBuf;
    const DWORD size = static_cast<DWORD>(frame.payload.size());
    if (FAILED(MFCreateMemoryBuffer(size, &inBuf))) {
        return false;
    }
    BYTE* dst = nullptr;
    if (FAILED(inBuf->Lock(&dst, nullptr, nullptr))) {
        return false;
    }
    std::memcpy(dst, frame.payload.constData(), size);
    inBuf->Unlock();
    inBuf->SetCurrentLength(size);

    ComPtr<IMFSample> inSample;
    if (FAILED(MFCreateSample(&inSample))) {
        return false;
    }
    inSample->AddBuffer(inBuf.Get());
    inSample->SetSampleTime(static_cast<LONGLONG>(m_impl->sampleIndex++) * 333333LL);

    HRESULT hr = m_impl->mft->ProcessInput(0, inSample.Get(), 0);
    if (FAILED(hr)) {
        NYAN_LOG_WARN("H264", QStringLiteral("Encoder ProcessInput failed: 0x%1").arg(static_cast<uint32_t>(hr), 8, 16, QLatin1Char('0')));
        return false;
    }

    bool decodedAny = false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        MFT_OUTPUT_DATA_BUFFER outData{};
        ComPtr<IMFSample> allocSample;
        if (!m_impl->outputProvidesSamples) {
            if (FAILED(MFCreateSample(&allocSample))) {
                break;
            }
            ComPtr<IMFMediaBuffer> outBuf;
            if (FAILED(MFCreateMemoryBuffer(m_impl->outputBufSize, &outBuf))) {
                break;
            }
            allocSample->AddBuffer(outBuf.Get());
            outData.pSample = allocSample.Get();
        }

        DWORD status = 0;
        hr = m_impl->mft->ProcessOutput(0, 1, &outData, &status);
        if (outData.pEvents) {
            outData.pEvents->Release();
            outData.pEvents = nullptr;
        }

        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (!m_impl->configureOutputNv12()) {
                break;
            }
            continue;
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            break;
        }
        if (FAILED(hr)) {
            NYAN_LOG_WARN("H264", QStringLiteral("Decoder ProcessOutput failed: 0x%1").arg(static_cast<uint32_t>(hr), 8, 16, QLatin1Char('0')));
            break;
        }

        if (outData.pSample) {
            ComPtr<IMFMediaBuffer> outBuf;
            if (SUCCEEDED(outData.pSample->ConvertToContiguousBuffer(&outBuf)) && outBuf) {
                BYTE* nv12Ptr = nullptr;
                DWORD nv12Len = 0;
                if (SUCCEEDED(outBuf->Lock(&nv12Ptr, nullptr, &nv12Len)) && nv12Ptr) {
                    const int dispW = std::min<int>(frame.width, m_impl->outputWidth > 0 ? m_impl->outputWidth : frame.width);
                    const int dispH = std::min<int>(frame.height, m_impl->outputHeight > 0 ? m_impl->outputHeight : frame.height);
                    const int stride = std::max(dispW, m_impl->outputStride);
                    const int planeH = std::max(dispH, m_impl->outputPlaneHeight);
                    const size_t minNeeded = static_cast<size_t>(stride) * static_cast<size_t>(planeH) * 3 / 2;

                    if (nv12Len >= minNeeded) {
                        QImage img(dispW, dispH, QImage::Format_RGB32);
                        nv12ToBgra(nv12Ptr, stride, planeH, dispW, dispH, img.bits(), static_cast<int>(img.bytesPerLine()));
                        outImage = std::move(img);
                        decodedAny = true;
                    }
                    outBuf->Unlock();
                }
            }
            if (m_impl->outputProvidesSamples) {
                outData.pSample->Release();
            }
        }
    }

    return decodedAny;
}

} // namespace nyandesk
