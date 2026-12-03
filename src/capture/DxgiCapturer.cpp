#include "capture/DxgiCapturer.h"
#include "core/Logger.h"

#include <QDateTime>
#include <algorithm>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace nyandesk {

DxgiCapturer::~DxgiCapturer() {
    shutdown();
}

bool DxgiCapturer::initialize(const MonitorInfo& monitor) {
    shutdown();
    m_monitor = monitor;

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        return false;
    }

    ComPtr<IDXGIAdapter1> matchedAdapter;
    ComPtr<IDXGIOutput> matchedOutput;
    ComPtr<IDXGIAdapter1> fallbackAdapter;
    ComPtr<IDXGIOutput> fallbackOutput;

    for (UINT aIdx = 0; ; ++aIdx) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(aIdx, &adapter) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        for (UINT oIdx = 0; ; ++oIdx) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(oIdx, &output) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(output->GetDesc(&desc))) {
                const RECT& r = desc.DesktopCoordinates;
                if (!fallbackOutput) {
                    fallbackAdapter = adapter;
                    fallbackOutput = output;
                }
                if (r.left == monitor.x && r.top == monitor.y &&
                    (r.right - r.left) == monitor.width &&
                    (r.bottom - r.top) == monitor.height) {
                    matchedAdapter = adapter;
                    matchedOutput = output;
                    break;
                }
            }
        }
        if (matchedOutput) {
            break;
        }
    }

    if (!matchedOutput) {
        matchedAdapter = fallbackAdapter;
        matchedOutput = fallbackOutput;
    }
    if (!matchedOutput || !matchedAdapter) {
        return false;
    }

    D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };
    D3D_FEATURE_LEVEL selectedLevel{};

    hr = D3D11CreateDevice(matchedAdapter.Get(),
                           D3D_DRIVER_TYPE_UNKNOWN,
                           nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                           featureLevels,
                           static_cast<UINT>(std::size(featureLevels)),
                           D3D11_SDK_VERSION,
                           &m_device,
                           &selectedLevel,
                           &m_context);
    if (FAILED(hr)) {
        return false;
    }

    ComPtr<IDXGIOutput1> output1;
    hr = matchedOutput.As(&output1);
    if (FAILED(hr)) {
        shutdown();
        return false;
    }

    hr = output1->DuplicateOutput(m_device.Get(), &m_duplication);
    if (FAILED(hr)) {
        NYAN_LOG_WARN("DXGI", QStringLiteral("DuplicateOutput failed with HRESULT 0x%1")
                                  .arg(static_cast<uint32_t>(hr), 8, 16, QLatin1Char('0')));
        shutdown();
        return false;
    }

    DXGI_OUTDUPL_DESC duplDesc{};
    m_duplication->GetDesc(&duplDesc);
    m_width = static_cast<int>(duplDesc.ModeDesc.Width);
    m_height = static_cast<int>(duplDesc.ModeDesc.Height);
    m_hasDesktopBuffer = false;
    m_lastDesktopBgra.clear();
    return m_width > 0 && m_height > 0;
}

bool DxgiCapturer::ensureStagingTexture(const D3D11_TEXTURE2D_DESC& srcDesc) {
    if (m_stagingTex) {
        D3D11_TEXTURE2D_DESC cur{};
        m_stagingTex->GetDesc(&cur);
        if (cur.Width == srcDesc.Width && cur.Height == srcDesc.Height && cur.Format == srcDesc.Format) {
            return true;
        }
        m_stagingTex.Reset();
    }

    D3D11_TEXTURE2D_DESC stagingDesc{};
    stagingDesc.Width = srcDesc.Width;
    stagingDesc.Height = srcDesc.Height;
    stagingDesc.MipLevels = 1;
    stagingDesc.ArraySize = 1;
    stagingDesc.Format = srcDesc.Format;
    stagingDesc.SampleDesc.Count = 1;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    return SUCCEEDED(m_device->CreateTexture2D(&stagingDesc, nullptr, &m_stagingTex));
}

CaptureStatus DxgiCapturer::captureFrame(CapturedFrame& outFrame, int timeoutMs) {
    if (!m_duplication || !m_context) {
        return CaptureStatus::NeedReinit;
    }

    DXGI_OUTDUPL_FRAME_INFO frameInfo{};
    ComPtr<IDXGIResource> desktopRes;
    HRESULT hr = m_duplication->AcquireNextFrame(static_cast<UINT>(std::max(0, timeoutMs)), &frameInfo, &desktopRes);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        return CaptureStatus::NoChange;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        return CaptureStatus::NeedReinit;
    }
    if (FAILED(hr)) {
        return CaptureStatus::Failed;
    }

    auto releaseGuard = [&]() {
        m_duplication->ReleaseFrame();
    };

    const bool desktopUpdated = frameInfo.LastPresentTime.QuadPart != 0 || !m_hasDesktopBuffer;
    std::vector<QRect> dirtyRects;
    bool fullDirty = !m_hasDesktopBuffer;

    if (desktopUpdated) {
        ComPtr<ID3D11Texture2D> gpuTex;
        hr = desktopRes.As(&gpuTex);
        if (FAILED(hr)) {
            releaseGuard();
            return CaptureStatus::Failed;
        }

        D3D11_TEXTURE2D_DESC desc{};
        gpuTex->GetDesc(&desc);
        if (!ensureStagingTexture(desc)) {
            releaseGuard();
            return CaptureStatus::Failed;
        }

        // Read DXGI dirty rectangles if available
        if (frameInfo.TotalMetadataBufferSize > 0 && !fullDirty) {
            if (m_metaBuffer.size() < frameInfo.TotalMetadataBufferSize) {
                m_metaBuffer.resize(frameInfo.TotalMetadataBufferSize);
            }
            UINT moveBytes = 0;
            HRESULT hrMove = m_duplication->GetFrameMoveRects(
                static_cast<UINT>(m_metaBuffer.size()),
                reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(m_metaBuffer.data()),
                &moveBytes);
            if (SUCCEEDED(hrMove) && moveBytes > 0) {
                fullDirty = true; // Move rects invalidate wider region; let tile diff detect cleanly
            } else {
                UINT dirtyBytes = 0;
                HRESULT hrDirty = m_duplication->GetFrameDirtyRects(
                    static_cast<UINT>(m_metaBuffer.size()),
                    reinterpret_cast<RECT*>(m_metaBuffer.data()),
                    &dirtyBytes);
                if (SUCCEEDED(hrDirty) && dirtyBytes > 0) {
                    const size_t count = dirtyBytes / sizeof(RECT);
                    const auto* rects = reinterpret_cast<const RECT*>(m_metaBuffer.data());
                    dirtyRects.reserve(count);
                    for (size_t i = 0; i < count; ++i) {
                        const int rx = std::clamp<int>(rects[i].left, 0, static_cast<int>(desc.Width));
                        const int ry = std::clamp<int>(rects[i].top, 0, static_cast<int>(desc.Height));
                        const int rr = std::clamp<int>(rects[i].right, 0, static_cast<int>(desc.Width));
                        const int rb = std::clamp<int>(rects[i].bottom, 0, static_cast<int>(desc.Height));
                        if (rr > rx && rb > ry) {
                            dirtyRects.emplace_back(rx, ry, rr - rx, rb - ry);
                        }
                    }
                }
            }
        }

        m_context->CopyResource(m_stagingTex.Get(), gpuTex.Get());

        D3D11_MAPPED_SUBRESOURCE mapped{};
        hr = m_context->Map(m_stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr)) {
            releaseGuard();
            return CaptureStatus::Failed;
        }

        m_width = static_cast<int>(desc.Width);
        m_height = static_cast<int>(desc.Height);
        const int dstStride = m_width * 4;
        m_lastDesktopBgra.resize(static_cast<size_t>(dstStride) * static_cast<size_t>(m_height));

        const auto* srcBytes = static_cast<const uint8_t*>(mapped.pData);
        for (int y = 0; y < m_height; ++y) {
            std::memcpy(m_lastDesktopBgra.data() + static_cast<size_t>(y) * dstStride,
                        srcBytes + static_cast<size_t>(y) * mapped.RowPitch,
                        static_cast<size_t>(dstStride));
        }
        m_context->Unmap(m_stagingTex.Get(), 0);
        m_hasDesktopBuffer = true;
    }

    releaseGuard();

    if (!m_hasDesktopBuffer) {
        return CaptureStatus::NoChange;
    }

    outFrame.width = m_width;
    outFrame.height = m_height;
    outFrame.stride = m_width * 4;
    outFrame.monitorIndex = m_monitor.index;
    outFrame.timestampMs = QDateTime::currentMSecsSinceEpoch();
    outFrame.bgra = m_lastDesktopBgra;
    outFrame.dirtyRects = std::move(dirtyRects);
    outFrame.fullDirty = fullDirty || !desktopUpdated;

    // Composite live cursor onto output frame (keeping m_lastDesktopBgra clean)
    compositeCursorOntoBgra(outFrame.bgra, m_width, m_height, m_monitor);
    return CaptureStatus::Ok;
}

void DxgiCapturer::shutdown() {
    m_stagingTex.Reset();
    m_duplication.Reset();
    m_context.Reset();
    m_device.Reset();
    m_hasDesktopBuffer = false;
    m_lastDesktopBgra.clear();
    m_metaBuffer.clear();
}

} // namespace nyandesk
