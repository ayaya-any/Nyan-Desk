#pragma once

#include "core/Protocol.h"

#include <QElapsedTimer>
#include <QImage>
#include <QWidget>

namespace nyandesk::ui {

enum class CanvasViewMode {
    FitWindow,
    Original1To1,
};

class RemoteCanvasWidget : public QWidget {
    Q_OBJECT
public:
    explicit RemoteCanvasWidget(QWidget* parent = nullptr);

    void setFrame(const QImage& image);
    QImage currentFrame() const { return m_frame; }

    void setViewMode(CanvasViewMode mode);
    CanvasViewMode viewMode() const { return m_viewMode; }

    void setInputEnabled(bool enabled) { m_inputEnabled = enabled; }
    void setPlaceholderText(const QString& text) { m_placeholderText = text; update(); }

signals:
    void mouseEventGenerated(const nyandesk::MouseEventMsg& msg);
    void keyEventGenerated(const nyandesk::KeyEventMsg& msg);
    void filesDropped(const QStringList& localFilePaths);
    void toggleFullscreenRequested();

protected:
    void paintEvent(QPaintEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    bool focusNextPrevChild(bool next) override;
    bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragLeaveEvent(QDragLeaveEvent* event) override;
    void dropEvent(QDropEvent* event) override;
    QSize sizeHint() const override;

private:
    QRectF targetImageRect() const;
    bool mapPointToNormalized(const QPointF& pos, double& nx, double& ny) const;
    void emitMouseAction(MouseAction action, const QPointF& pos, int32_t wheelDelta = 0);

    QImage m_frame;
    CanvasViewMode m_viewMode = CanvasViewMode::FitWindow;
    bool m_inputEnabled = true;
    bool m_dragHovering = false;
    QString m_placeholderText;
    QElapsedTimer m_moveThrottle;
};

} // namespace nyandesk::ui
