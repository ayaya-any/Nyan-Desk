#include "ui/RemoteCanvasWidget.h"
#include "ui/fluent/FluentTheme.h"

#include <windows.h>

#include <QDragEnterEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QUrl>
#include <QWheelEvent>
#include <algorithm>

namespace nyandesk::ui {

RemoteCanvasWidget::RemoteCanvasWidget(QWidget* parent) : QWidget(parent) {
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setAcceptDrops(true);
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    m_placeholderText = QStringLiteral("正在等待远端桌面画面...");
    m_moveThrottle.start();
}

void RemoteCanvasWidget::setFrame(const QImage& image) {
    const bool sizeChanged = (m_frame.size() != image.size());
    m_frame = image;
    if (sizeChanged && m_viewMode == CanvasViewMode::Original1To1) {
        setFixedSize(m_frame.size());
        updateGeometry();
    }
    update();
}

void RemoteCanvasWidget::setViewMode(CanvasViewMode mode) {
    if (m_viewMode == mode) return;
    m_viewMode = mode;
    if (m_viewMode == CanvasViewMode::Original1To1 && !m_frame.isNull()) {
        setFixedSize(m_frame.size());
    } else {
        setMinimumSize(320, 200);
        setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
    }
    updateGeometry();
    update();
}

QSize RemoteCanvasWidget::sizeHint() const {
    if (m_viewMode == CanvasViewMode::Original1To1 && !m_frame.isNull()) {
        return m_frame.size();
    }
    return QSize(1280, 720);
}

QRectF RemoteCanvasWidget::targetImageRect() const {
    if (m_frame.isNull() || width() <= 0 || height() <= 0) {
        return {};
    }
    if (m_viewMode == CanvasViewMode::Original1To1) {
        return QRectF(0, 0, m_frame.width(), m_frame.height());
    }

    const qreal imgAspect = static_cast<qreal>(m_frame.width()) / static_cast<qreal>(m_frame.height());
    const qreal winAspect = static_cast<qreal>(width()) / static_cast<qreal>(height());

    qreal drawW = width();
    qreal drawH = height();
    if (winAspect > imgAspect) {
        drawW = drawH * imgAspect;
    } else {
        drawH = drawW / imgAspect;
    }
    const qreal x = (width() - drawW) * 0.5;
    const qreal y = (height() - drawH) * 0.5;
    return QRectF(x, y, drawW, drawH);
}

bool RemoteCanvasWidget::mapPointToNormalized(const QPointF& pos, double& nx, double& ny) const {
    const QRectF r = targetImageRect();
    if (r.isEmpty() || !r.contains(pos)) {
        return false;
    }
    nx = std::clamp((pos.x() - r.left()) / std::max(1.0, r.width()), 0.0, 1.0);
    ny = std::clamp((pos.y() - r.top()) / std::max(1.0, r.height()), 0.0, 1.0);
    return true;
}

void RemoteCanvasWidget::emitMouseAction(MouseAction action, const QPointF& pos, int32_t wheelDelta) {
    if (!m_inputEnabled || m_frame.isNull()) return;
    double nx = 0.0, ny = 0.0;
    if (!mapPointToNormalized(pos, nx, ny)) {
        return;
    }
    MouseEventMsg msg;
    msg.action = action;
    msg.normX = nx;
    msg.normY = ny;
    msg.wheelDelta = wheelDelta;
    emit mouseEventGenerated(msg);
}

void RemoteCanvasWidget::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.fillRect(rect(), QColor(0x11, 0x13, 0x18));

    if (!m_frame.isNull()) {
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        p.drawImage(targetImageRect(), m_frame);
    } else {
        p.setPen(QColor(255, 255, 255, 190));
        p.setFont(FluentTheme::subtitleFont());
        p.drawText(rect(), Qt::AlignCenter, m_placeholderText);
    }

    if (m_dragHovering) {
        const auto& pal = FluentTheme::instance().palette();
        p.setRenderHint(QPainter::Antialiasing, true);
        p.fillRect(rect(), QColor(0, 0, 0, 145));
        const QRectF box = QRectF(rect()).adjusted(48, 48, -48, -48);
        p.setPen(QPen(pal.accent, 2.5, Qt::DashLine));
        p.setBrush(QColor(pal.accent.red(), pal.accent.green(), pal.accent.blue(), 42));
        p.drawRoundedRect(box, 14.0, 14.0);
        p.setPen(Qt::white);
        p.setFont(FluentTheme::titleFont());
        p.drawText(box, Qt::AlignCenter, QStringLiteral("松开鼠标即可上传文件至远端桌面"));
    }
}

void RemoteCanvasWidget::mouseMoveEvent(QMouseEvent* event) {
    if (m_moveThrottle.elapsed() >= 8) {
        m_moveThrottle.restart();
        emitMouseAction(MouseAction::Move, event->position());
    }
    QWidget::mouseMoveEvent(event);
}

void RemoteCanvasWidget::mousePressEvent(QMouseEvent* event) {
    setFocus(Qt::MouseFocusReason);
    MouseAction act = MouseAction::Move;
    switch (event->button()) {
        case Qt::LeftButton:    act = MouseAction::LeftDown; break;
        case Qt::RightButton:   act = MouseAction::RightDown; break;
        case Qt::MiddleButton:  act = MouseAction::MiddleDown; break;
        case Qt::BackButton:    act = MouseAction::X1Down; break;
        case Qt::ForwardButton: act = MouseAction::X2Down; break;
        default: return;
    }
    emitMouseAction(act, event->position());
    event->accept();
}

void RemoteCanvasWidget::mouseReleaseEvent(QMouseEvent* event) {
    MouseAction act = MouseAction::Move;
    switch (event->button()) {
        case Qt::LeftButton:    act = MouseAction::LeftUp; break;
        case Qt::RightButton:   act = MouseAction::RightUp; break;
        case Qt::MiddleButton:  act = MouseAction::MiddleUp; break;
        case Qt::BackButton:    act = MouseAction::X1Up; break;
        case Qt::ForwardButton: act = MouseAction::X2Up; break;
        default: return;
    }
    emitMouseAction(act, event->position());
    event->accept();
}

void RemoteCanvasWidget::wheelEvent(QWheelEvent* event) {
    const QPoint delta = event->angleDelta();
    if (delta.y() != 0) {
        emitMouseAction(MouseAction::WheelVertical, event->position(), delta.y());
    }
    if (delta.x() != 0) {
        emitMouseAction(MouseAction::WheelHorizontal, event->position(), delta.x());
    }
    event->accept();
}

bool RemoteCanvasWidget::focusNextPrevChild(bool) {
    return false; // Forward Tab directly to remote machine
}

bool RemoteCanvasWidget::nativeEvent(const QByteArray& eventType, void* message, qintptr* result) {
    if (eventType == "windows_generic_MSG" && message && hasFocus() && m_inputEnabled && !m_frame.isNull()) {
        auto* msg = static_cast<MSG*>(message);
        if (msg->message == WM_KEYDOWN || msg->message == WM_KEYUP ||
            msg->message == WM_SYSKEYDOWN || msg->message == WM_SYSKEYUP) {
            const uint32_t vk = static_cast<uint32_t>(msg->wParam);
            const bool isDown = (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN);

            // Ctrl+Alt+F toggles local fullscreen conveniently
            if (isDown && vk == 'F' && (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_MENU) & 0x8000)) {
                emit toggleFullscreenRequested();
                *result = 0;
                return true;
            }

            KeyEventMsg keyMsg;
            keyMsg.virtualKey = vk;
            keyMsg.scanCode = static_cast<uint16_t>((msg->lParam >> 16) & 0xFF);
            keyMsg.isExtended = ((msg->lParam >> 24) & 1) != 0;
            keyMsg.isDown = isDown;
            emit keyEventGenerated(keyMsg);
            *result = 0;
            return true;
        }
    }
    return QWidget::nativeEvent(eventType, message, result);
}

void RemoteCanvasWidget::dragEnterEvent(QDragEnterEvent* event) {
    if (event->mimeData()->hasUrls()) {
        m_dragHovering = true;
        update();
        event->acceptProposedAction();
    }
}

void RemoteCanvasWidget::dragLeaveEvent(QDragLeaveEvent*) {
    m_dragHovering = false;
    update();
}

void RemoteCanvasWidget::dropEvent(QDropEvent* event) {
    m_dragHovering = false;
    update();
    QStringList files;
    for (const QUrl& u : event->mimeData()->urls()) {
        if (u.isLocalFile()) {
            files.push_back(u.toLocalFile());
        }
    }
    if (!files.isEmpty()) {
        emit filesDropped(files);
        event->acceptProposedAction();
    }
}

} // namespace nyandesk::ui
