#include "capture/ScreenCapture.h"
#include "capture/DxgiCapturer.h"
#include "capture/GdiCapturer.h"
#include "core/Logger.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

namespace nyandesk {

namespace {

struct MonitorEnumCtx {
    QVector<MonitorInfo> monitors;
};

BOOL CALLBACK monitorEnumProc(HMONITOR hMon, HDC, LPRECT, LPARAM lParam) {
    auto* ctx = reinterpret_cast<MonitorEnumCtx*>(lParam);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) {
        return TRUE;
    }

    MonitorInfo info;
    info.index = static_cast<int32_t>(ctx->monitors.size());
    info.x = mi.rcMonitor.left;
    info.y = mi.rcMonitor.top;
    info.width = mi.rcMonitor.right - mi.rcMonitor.left;
    info.height = mi.rcMonitor.bottom - mi.rcMonitor.top;
    info.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;

    const QString devName = QString::fromWCharArray(mi.szDevice);
    info.name = info.isPrimary
                    ? QStringLiteral("主显示器 (%1x%2)").arg(info.width).arg(info.height)
                    : QStringLiteral("显示器 %1 (%2x%3)").arg(info.index + 1).arg(info.width).arg(info.height);
    if (!devName.isEmpty()) {
        info.name += QStringLiteral(" [%1]").arg(devName.section(QLatin1Char('\\'), -1));
    }

    info.dpiScale = 1.0f;
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static auto getDpiFn = []() -> GetDpiForMonitorFn {
        HMODULE mod = LoadLibraryW(L"Shcore.dll");
        return mod ? reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(mod, "GetDpiForMonitor")) : nullptr;
    }();
    if (getDpiFn) {
        UINT dpiX = 96, dpiY = 96;
        if (SUCCEEDED(getDpiFn(hMon, 0 /* MDT_EFFECTIVE_DPI */, &dpiX, &dpiY)) && dpiX > 0) {
            info.dpiScale = static_cast<float>(dpiX) / 96.0f;
        }
    }

    ctx->monitors.push_back(std::move(info));
    return TRUE;
}

} // namespace

QVector<MonitorInfo> enumerateMonitors() {
    MonitorEnumCtx ctx;
    EnumDisplayMonitors(nullptr, nullptr, monitorEnumProc, reinterpret_cast<LPARAM>(&ctx));

    // Place primary monitor first and reassign sequential indices
    std::stable_sort(ctx.monitors.begin(), ctx.monitors.end(), [](const MonitorInfo& a, const MonitorInfo& b) {
        if (a.isPrimary != b.isPrimary) return a.isPrimary > b.isPrimary;
        if (a.x != b.x) return a.x < b.x;
        return a.y < b.y;
    });
    for (int i = 0; i < ctx.monitors.size(); ++i) {
        ctx.monitors[i].index = i;
        const auto& m = ctx.monitors[i];
        ctx.monitors[i].name = m.isPrimary
                                   ? QStringLiteral("显示器 %1 · 主屏 (%2×%3)").arg(i + 1).arg(m.width).arg(m.height)
                                   : QStringLiteral("显示器 %1 (%2×%3)").arg(i + 1).arg(m.width).arg(m.height);
    }

    if (ctx.monitors.isEmpty()) {
        MonitorInfo fallback;
        fallback.index = 0;
        fallback.width = std::max(1, GetSystemMetrics(SM_CXSCREEN));
        fallback.height = std::max(1, GetSystemMetrics(SM_CYSCREEN));
        fallback.isPrimary = true;
        fallback.name = QStringLiteral("主显示器 (%1×%2)").arg(fallback.width).arg(fallback.height);
        ctx.monitors.push_back(fallback);
    }
    return ctx.monitors;
}

void compositeCursorOntoBgra(std::vector<uint8_t>& bgra,
                             int width,
                             int height,
                             const MonitorInfo& monitor) {
    if (bgra.size() < static_cast<size_t>(width) * static_cast<size_t>(height) * 4) {
        return;
    }

    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) {
        return;
    }

    ICONINFO ii{};
    if (!GetIconInfo(ci.hCursor, &ii)) {
        return;
    }

    const int curX = ci.ptScreenPos.x - static_cast<int>(ii.xHotspot) - monitor.x;
    const int curY = ci.ptScreenPos.y - static_cast<int>(ii.yHotspot) - monitor.y;

    int curW = 32;
    int curH = 32;
    BITMAP bm{};
    if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm)) {
        curW = bm.bmWidth;
        curH = std::abs(bm.bmHeight);
    } else if (ii.hbmMask && GetObjectW(ii.hbmMask, sizeof(bm), &bm)) {
        curW = bm.bmWidth;
        curH = std::abs(bm.bmHeight) / 2;
    }

    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);

    if (curW <= 0 || curH <= 0 || curW > 256 || curH > 256) {
        return;
    }
    if (curX + curW <= 0 || curY + curH <= 0 || curX >= width || curY >= height) {
        return;
    }

    const int x0 = std::max(0, curX);
    const int y0 = std::max(0, curY);
    const int x1 = std::min(width, curX + curW);
    const int y1 = std::min(height, curY + curH);
    const int patchW = x1 - x0;
    const int patchH = y1 - y0;
    if (patchW <= 0 || patchH <= 0) {
        return;
    }

    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = patchW;
    bmi.bmiHeader.biHeight = -patchH; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dibBits = nullptr;
    HBITMAP dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
    if (dib && dibBits) {
        HGDIOBJ oldBmp = SelectObject(memDc, dib);
        auto* patch = static_cast<uint8_t*>(dibBits);

        // Copy underlying screen region into patch so XOR/alpha cursors blend accurately
        for (int row = 0; row < patchH; ++row) {
            const uint8_t* src = bgra.data() + (static_cast<size_t>(y0 + row) * width + x0) * 4;
            std::memcpy(patch + static_cast<size_t>(row) * patchW * 4, src, static_cast<size_t>(patchW) * 4);
        }

        DrawIconEx(memDc, curX - x0, curY - y0, ci.hCursor, curW, curH, 0, nullptr, DI_NORMAL);
        GdiFlush();

        for (int row = 0; row < patchH; ++row) {
            uint8_t* dst = bgra.data() + (static_cast<size_t>(y0 + row) * width + x0) * 4;
            const uint8_t* src = patch + static_cast<size_t>(row) * patchW * 4;
            for (int col = 0; col < patchW; ++col) {
                dst[col * 4 + 0] = src[col * 4 + 0];
                dst[col * 4 + 1] = src[col * 4 + 1];
                dst[col * 4 + 2] = src[col * 4 + 2];
                dst[col * 4 + 3] = 255;
            }
        }

        SelectObject(memDc, oldBmp);
        DeleteObject(dib);
    }

    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
}

// ---------------- ScreenCaptureManager ----------------

ScreenCaptureManager::ScreenCaptureManager() {
    m_monitors = enumerateMonitors();
}

ScreenCaptureManager::~ScreenCaptureManager() {
    shutdown();
}

bool ScreenCaptureManager::setMonitor(int monitorIndex, CaptureBackend preferredBackend) {
    m_monitors = enumerateMonitors();
    m_preferredBackend = preferredBackend;
    m_activeIndex = std::clamp(monitorIndex, 0, static_cast<int>(m_monitors.size()) - 1);
    m_consecutiveReinitFailures = 0;
    return initCapturer();
}

bool ScreenCaptureManager::initCapturer() {
    shutdown();
    if (m_monitors.isEmpty()) {
        m_monitors = enumerateMonitors();
    }
    if (m_activeIndex < 0 || m_activeIndex >= m_monitors.size()) {
        m_activeIndex = 0;
    }

    const MonitorInfo& mon = m_monitors[m_activeIndex];

    if (m_preferredBackend == CaptureBackend::AutoDxgi) {
        auto dxgi = std::make_unique<DxgiCapturer>();
        if (dxgi->initialize(mon)) {
            m_capturer = std::move(dxgi);
            NYAN_LOG_INFO("Capture", QStringLiteral("Initialized DXGI capturer on monitor %1 (%2x%3)")
                                         .arg(mon.index)
                                         .arg(mon.width)
                                         .arg(mon.height));
            return true;
        }
        NYAN_LOG_WARN("Capture", QStringLiteral("DXGI initialization failed, falling back to GDI"));
    }

    auto gdi = std::make_unique<GdiCapturer>();
    if (gdi->initialize(mon)) {
        m_capturer = std::move(gdi);
        NYAN_LOG_INFO("Capture", QStringLiteral("Initialized GDI capturer on monitor %1 (%2x%3)")
                                     .arg(mon.index)
                                     .arg(mon.width)
                                     .arg(mon.height));
        return true;
    }

    NYAN_LOG_ERROR("Capture", QStringLiteral("Both DXGI and GDI capturers failed to initialize."));
    return false;
}

CaptureStatus ScreenCaptureManager::capture(CapturedFrame& outFrame, int timeoutMs) {
    if (!m_capturer && !initCapturer()) {
        return CaptureStatus::Failed;
    }

    const CaptureStatus st = m_capturer->captureFrame(outFrame, timeoutMs);
    if (st == CaptureStatus::Ok) {
        m_consecutiveReinitFailures = 0;
        return st;
    }
    if (st == CaptureStatus::NoChange) {
        return st;
    }

    // NeedReinit or Failed -> attempt reinitialization; after repeated failures switch to GDI
    ++m_consecutiveReinitFailures;
    NYAN_LOG_WARN("Capture", QStringLiteral("Capture reported status %1 (attempt %2), reinitializing")
                                 .arg(static_cast<int>(st))
                                 .arg(m_consecutiveReinitFailures));

    m_monitors = enumerateMonitors();
    if (m_consecutiveReinitFailures >= 3 && m_capturer && m_capturer->backendName().contains(QStringLiteral("DXGI"))) {
        NYAN_LOG_WARN("Capture", QStringLiteral("Switching temporarily to GDI fallback after repeated DXGI access loss"));
        shutdown();
        auto gdi = std::make_unique<GdiCapturer>();
        if (gdi->initialize(activeMonitor())) {
            m_capturer = std::move(gdi);
            return m_capturer->captureFrame(outFrame, timeoutMs);
        }
    } else if (initCapturer()) {
        return m_capturer->captureFrame(outFrame, timeoutMs);
    }

    return CaptureStatus::Failed;
}

void ScreenCaptureManager::shutdown() {
    if (m_capturer) {
        m_capturer->shutdown();
        m_capturer.reset();
    }
}

MonitorInfo ScreenCaptureManager::activeMonitor() const {
    if (m_activeIndex >= 0 && m_activeIndex < m_monitors.size()) {
        return m_monitors[m_activeIndex];
    }
    return {};
}

QString ScreenCaptureManager::activeBackendName() const {
    return m_capturer ? m_capturer->backendName() : QStringLiteral("None");
}

} // namespace nyandesk
