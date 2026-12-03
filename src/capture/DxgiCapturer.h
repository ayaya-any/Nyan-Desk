#pragma once

#include "capture/ScreenCapture.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <vector>

namespace nyandesk {

class DxgiCapturer final : public IScreenCapturer {
public:
    DxgiCapturer() = default;
    ~DxgiCapturer() override;

    bool initialize(const MonitorInfo& monitor) override;
    CaptureStatus captureFrame(CapturedFrame& outFrame, int timeoutMs) override;
    void shutdown() override;
    QString backendName() const override { return QStringLiteral("DXGI Desktop Duplication"); }

private:
    bool ensureStagingTexture(const D3D11_TEXTURE2D_DESC& desc);

    MonitorInfo m_monitor;
    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> m_duplication;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_stagingTex;
    int m_width = 0;
    int m_height = 0;
    bool m_hasDesktopBuffer = false;
    std::vector<uint8_t> m_lastDesktopBgra;
    std::vector<uint8_t> m_metaBuffer;
};

} // namespace nyandesk
