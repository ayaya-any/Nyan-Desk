#include "capture/GdiCapturer.h"

#include <QDateTime>
#include <cstring>

namespace nyandesk {

GdiCapturer::~GdiCapturer() {
    shutdown();
}

bool GdiCapturer::initialize(const MonitorInfo& monitor) {
    shutdown();
    if (monitor.width <= 0 || monitor.height <= 0) {
        return false;
    }

    m_monitor = monitor;
    m_width = monitor.width;
    m_height = monitor.height;

    m_screenDc = GetDC(nullptr);
    if (!m_screenDc) {
        return false;
    }
    m_memDc = CreateCompatibleDC(m_screenDc);
    if (!m_memDc) {
        shutdown();
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = m_width;
    bmi.bmiHeader.biHeight = -m_height; // top-down BGRA
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    m_dib = CreateDIBSection(m_memDc, &bmi, DIB_RGB_COLORS, &m_bits, nullptr, 0);
    if (!m_dib || !m_bits) {
        shutdown();
        return false;
    }

    m_oldObj = SelectObject(m_memDc, m_dib);
    return true;
}

CaptureStatus GdiCapturer::captureFrame(CapturedFrame& outFrame, int /*timeoutMs*/) {
    if (!m_screenDc || !m_memDc || !m_bits) {
        return CaptureStatus::NeedReinit;
    }

    if (!BitBlt(m_memDc, 0, 0, m_width, m_height, m_screenDc, m_monitor.x, m_monitor.y, SRCCOPY | CAPTUREBLT)) {
        return CaptureStatus::Failed;
    }
    GdiFlush();

    const size_t totalBytes = static_cast<size_t>(m_width) * static_cast<size_t>(m_height) * 4;
    outFrame.width = m_width;
    outFrame.height = m_height;
    outFrame.stride = m_width * 4;
    outFrame.monitorIndex = m_monitor.index;
    outFrame.timestampMs = QDateTime::currentMSecsSinceEpoch();
    outFrame.bgra.resize(totalBytes);
    std::memcpy(outFrame.bgra.data(), m_bits, totalBytes);
    outFrame.dirtyRects.clear();
    outFrame.fullDirty = true;

    compositeCursorOntoBgra(outFrame.bgra, m_width, m_height, m_monitor);
    return CaptureStatus::Ok;
}

void GdiCapturer::shutdown() {
    if (m_memDc && m_oldObj) {
        SelectObject(m_memDc, m_oldObj);
        m_oldObj = nullptr;
    }
    if (m_dib) {
        DeleteObject(m_dib);
        m_dib = nullptr;
    }
    if (m_memDc) {
        DeleteDC(m_memDc);
        m_memDc = nullptr;
    }
    if (m_screenDc) {
        ReleaseDC(nullptr, m_screenDc);
        m_screenDc = nullptr;
    }
    m_bits = nullptr;
}

} // namespace nyandesk
