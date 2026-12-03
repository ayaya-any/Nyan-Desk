#pragma once

#include "capture/ScreenCapture.h"

#include <windows.h>

namespace nyandesk {

class GdiCapturer final : public IScreenCapturer {
public:
    GdiCapturer() = default;
    ~GdiCapturer() override;

    bool initialize(const MonitorInfo& monitor) override;
    CaptureStatus captureFrame(CapturedFrame& outFrame, int timeoutMs) override;
    void shutdown() override;
    QString backendName() const override { return QStringLiteral("GDI BitBlt"); }

private:
    MonitorInfo m_monitor;
    HDC m_screenDc = nullptr;
    HDC m_memDc = nullptr;
    HBITMAP m_dib = nullptr;
    HGDIOBJ m_oldObj = nullptr;
    void* m_bits = nullptr;
    int m_width = 0;
    int m_height = 0;
};

} // namespace nyandesk
