#pragma once

#include "core/AppSettings.h"
#include "core/Protocol.h"

#include <QRect>
#include <QString>
#include <QVector>
#include <cstdint>
#include <memory>
#include <vector>

namespace nyandesk {

struct CapturedFrame {
    int width = 0;
    int height = 0;
    int stride = 0;
    int monitorIndex = 0;
    int64_t timestampMs = 0;
    std::vector<uint8_t> bgra;
    std::vector<QRect> dirtyRects;
    bool fullDirty = true;
};

enum class CaptureStatus {
    Ok,
    NoChange,
    NeedReinit,
    Failed
};

class IScreenCapturer {
public:
    virtual ~IScreenCapturer() = default;
    virtual bool initialize(const MonitorInfo& monitor) = 0;
    virtual CaptureStatus captureFrame(CapturedFrame& outFrame, int timeoutMs) = 0;
    virtual void shutdown() = 0;
    virtual QString backendName() const = 0;
};

QVector<MonitorInfo> enumerateMonitors();

// Helper to draw the live Windows cursor onto a 32-bit BGRA monitor buffer
void compositeCursorOntoBgra(std::vector<uint8_t>& bgra,
                             int width,
                             int height,
                             const MonitorInfo& monitor);

// Manages DXGI primary + automatic GDI fallback and monitor switching
class ScreenCaptureManager {
public:
    ScreenCaptureManager();
    ~ScreenCaptureManager();

    bool setMonitor(int monitorIndex, CaptureBackend preferredBackend);
    CaptureStatus capture(CapturedFrame& outFrame, int timeoutMs);
    void shutdown();

    QVector<MonitorInfo> monitors() const { return m_monitors; }
    MonitorInfo activeMonitor() const;
    int activeMonitorIndex() const { return m_activeIndex; }
    QString activeBackendName() const;

private:
    bool initCapturer();

    QVector<MonitorInfo> m_monitors;
    int m_activeIndex = 0;
    CaptureBackend m_preferredBackend = CaptureBackend::AutoDxgi;
    std::unique_ptr<IScreenCapturer> m_capturer;
    int m_consecutiveReinitFailures = 0;
};

} // namespace nyandesk
