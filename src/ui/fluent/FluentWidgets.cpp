#include "ui/fluent/FluentWidgets.h"

#include <QFontMetrics>
#include <QHBoxLayout>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QStyleOptionComboBox>
#include <QVBoxLayout>
#include <algorithm>

namespace nyandesk::ui {

namespace {

QColor blendColors(const QColor& a, const QColor& b, qreal t) {
    t = std::clamp(t, 0.0, 1.0);
    return QColor::fromRgbF(
        a.redF() + (b.redF() - a.redF()) * t,
        a.greenF() + (b.greenF() - a.greenF()) * t,
        a.blueF() + (b.blueF() - a.blueF()) * t,
        a.alphaF() + (b.alphaF() - a.alphaF()) * t);
}

} // namespace

// ==================== FluentCard ====================

FluentCard::FluentCard(QWidget* parent) : QWidget(parent) {
    setAttribute(Qt::WA_Hover, true);
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, qOverload<>(&QWidget::update));
}

void FluentCard::setClickable(bool clickable) {
    m_clickable = clickable;
    setCursor(clickable ? Qt::PointingHandCursor : Qt::ArrowCursor);
    update();
}

void FluentCard::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const auto& pal = FluentTheme::instance().palette();
    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);

    QColor bg = (m_clickable && m_hovered) ? pal.cardBgHover : pal.cardBg;
    if (m_clickable && m_pressed) {
        bg = pal.controlBgPressed;
    }

    p.setPen(QPen(m_clickable && m_hovered ? pal.accent : pal.cardStroke, 1.0));
    p.setBrush(bg);
    p.drawRoundedRect(r, m_radius, m_radius);
}

void FluentCard::enterEvent(QEnterEvent*) {
    m_hovered = true;
    if (m_clickable) update();
}

void FluentCard::leaveEvent(QEvent*) {
    m_hovered = false;
    m_pressed = false;
    if (m_clickable) update();
}

void FluentCard::mousePressEvent(QMouseEvent* event) {
    if (m_clickable && event->button() == Qt::LeftButton) {
        m_pressed = true;
        update();
    }
    QWidget::mousePressEvent(event);
}

void FluentCard::mouseReleaseEvent(QMouseEvent* event) {
    if (m_clickable && m_pressed && event->button() == Qt::LeftButton) {
        m_pressed = false;
        update();
        if (rect().contains(event->pos())) {
            emit clicked();
        }
    }
    QWidget::mouseReleaseEvent(event);
}

// ==================== FluentButton ====================

FluentButton::FluentButton(const QString& text, Variant variant, QWidget* parent)
    : QAbstractButton(parent), m_variant(variant) {
    setText(text);
    setCursor(Qt::PointingHandCursor);
    setFocusPolicy(Qt::StrongFocus);
    setFont(FluentTheme::bodyFont());

    m_anim = new QVariantAnimation(this);
    m_anim->setDuration(130);
    connect(m_anim, &QVariantAnimation::valueChanged, this, [this](const QVariant& v) {
        m_hoverProgress = v.toReal();
        update();
    });
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, qOverload<>(&QWidget::update));
}

void FluentButton::setCompact(bool compact) {
    m_compact = compact;
    updateGeometry();
    update();
}

QSize FluentButton::sizeHint() const {
    const QFontMetrics fm(font());
    const int textW = text().isEmpty() ? 0 : fm.horizontalAdvance(text());
    const int iconW = m_glyph.isNull() ? 0 : (m_compact ? 16 : 18);
    const int gap = (!text().isEmpty() && !m_glyph.isNull()) ? 7 : 0;
    const int padX = m_compact ? (text().isEmpty() ? 8 : 10) : (text().isEmpty() ? 10 : 16);
    const int h = m_compact ? 28 : 34;
    return QSize(std::max(h, padX * 2 + iconW + gap + textW), h);
}

void FluentButton::enterEvent(QEnterEvent*) {
    m_hovered = true;
    m_anim->stop();
    m_anim->setStartValue(m_hoverProgress);
    m_anim->setEndValue(1.0);
    m_anim->start();
}

void FluentButton::leaveEvent(QEvent*) {
    m_hovered = false;
    m_pressed = false;
    m_anim->stop();
    m_anim->setStartValue(m_hoverProgress);
    m_anim->setEndValue(0.0);
    m_anim->start();
}

void FluentButton::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) {
        m_pressed = true;
        update();
    }
    QAbstractButton::mousePressEvent(event);
}

void FluentButton::mouseReleaseEvent(QMouseEvent* event) {
    m_pressed = false;
    update();
    QAbstractButton::mouseReleaseEvent(event);
}

void FluentButton::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const auto& pal = FluentTheme::instance().palette();
    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    constexpr qreal radius = 5.0;

    QColor bg, fg, border;
    bool drawBottomBevel = false;

    if (!isEnabled()) {
        bg = pal.controlBgPressed;
        fg = pal.textDisabled;
        border = pal.controlStroke;
    } else {
        switch (m_variant) {
            case Primary:
                bg = m_pressed ? pal.accentPressed : blendColors(pal.accent, pal.accentHover, m_hoverProgress);
                fg = pal.textOnAccent;
                border = Qt::transparent;
                break;
            case Danger: {
                const QColor baseDanger = pal.dark ? QColor(0xC4, 0x2B, 0x1C) : QColor(0xC4, 0x2B, 0x1C);
                bg = m_pressed ? baseDanger.darker(115) : blendColors(baseDanger, baseDanger.lighter(115), m_hoverProgress);
                fg = Qt::white;
                border = Qt::transparent;
                break;
            }
            case Subtle:
                bg = m_pressed ? pal.subtlePressed : blendColors(QColor(0, 0, 0, 0), pal.subtleHover, m_hoverProgress);
                fg = pal.textPrimary;
                border = Qt::transparent;
                break;
            case Standard:
            default:
                bg = m_pressed ? pal.controlBgPressed : blendColors(pal.controlBg, pal.controlBgHover, m_hoverProgress);
                fg = pal.textPrimary;
                border = pal.controlStroke;
                drawBottomBevel = !m_pressed;
                break;
        }
    }

    p.setPen(border == Qt::transparent ? Qt::NoPen : QPen(border, 1.0));
    p.setBrush(bg);
    p.drawRoundedRect(r, radius, radius);

    if (drawBottomBevel) {
        p.setPen(QPen(pal.controlStrokeBottom, 1.0));
        p.drawLine(QPointF(r.left() + radius, r.bottom()), QPointF(r.right() - radius, r.bottom()));
    }

    // Content layout (centered icon + text)
    p.setPen(fg);
    const QFontMetrics fm(font());
    const int textW = text().isEmpty() ? 0 : fm.horizontalAdvance(text());
    const int iconSize = m_compact ? 13 : 15;
    const int iconW = m_glyph.isNull() ? 0 : iconSize;
    const int gap = (!text().isEmpty() && !m_glyph.isNull()) ? 7 : 0;
    const int totalW = iconW + gap + textW;
    qreal x = (width() - totalW) / 2.0;

    if (!m_glyph.isNull()) {
        p.setFont(FluentTheme::iconFont(iconSize));
        p.drawText(QRectF(x, 0, iconW, height()), Qt::AlignCenter, QString(m_glyph));
        x += iconW + gap;
    }
    if (!text().isEmpty()) {
        QFont tf = font();
        if (m_variant == Primary || m_variant == Danger) {
            tf.setWeight(QFont::DemiBold);
        }
        p.setFont(tf);
        p.drawText(QRectF(x, 0, textW + 2, height()), Qt::AlignVCenter | Qt::AlignLeft, text());
    }
}

// ==================== FluentToggleSwitch ====================

FluentToggleSwitch::FluentToggleSwitch(QWidget* parent) : QAbstractButton(parent) {
    setCheckable(true);
    setCursor(Qt::PointingHandCursor);
    setFixedSize(44, 22);

    m_anim = new QVariantAnimation(this);
    m_anim->setDuration(150);
    m_anim->setEasingCurve(QEasingCurve::OutCubic);
    connect(m_anim, &QVariantAnimation::valueChanged, this, [this](const QVariant& v) {
        m_pos = v.toReal();
        update();
    });
    connect(this, &QAbstractButton::toggled, this, [this](bool checked) {
        m_anim->stop();
        m_anim->setStartValue(m_pos);
        m_anim->setEndValue(checked ? 1.0 : 0.0);
        m_anim->start();
    });
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, qOverload<>(&QWidget::update));
}

void FluentToggleSwitch::nextCheckState() {
    setChecked(!isChecked());
}

void FluentToggleSwitch::enterEvent(QEnterEvent*) {
    m_hovered = true;
    update();
}

void FluentToggleSwitch::leaveEvent(QEvent*) {
    m_hovered = false;
    update();
}

void FluentToggleSwitch::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const auto& pal = FluentTheme::instance().palette();
    const QRectF track(1.0, 1.0, width() - 2.0, height() - 2.0);
    const qreal trackRadius = track.height() / 2.0;

    if (isChecked()) {
        p.setPen(Qt::NoPen);
        p.setBrush(m_hovered ? pal.accentHover : pal.accent);
        p.drawRoundedRect(track, trackRadius, trackRadius);
    } else {
        p.setPen(QPen(m_hovered ? pal.textPrimary : pal.textSecondary, 1.2));
        p.setBrush(m_hovered ? pal.subtleHover : Qt::transparent);
        p.drawRoundedRect(track, trackRadius, trackRadius);
    }

    const qreal knobR = m_hovered ? 6.8 : 5.8;
    const qreal minX = track.left() + trackRadius;
    const qreal maxX = track.right() - trackRadius;
    const qreal cx = minX + (maxX - minX) * m_pos;
    const qreal cy = track.center().y();

    p.setPen(Qt::NoPen);
    p.setBrush(isChecked() ? pal.textOnAccent : (m_hovered ? pal.textPrimary : pal.textSecondary));
    p.drawEllipse(QPointF(cx, cy), knobR, knobR);
}

// ==================== FluentLineEdit ====================

FluentLineEdit::FluentLineEdit(QWidget* parent) : QLineEdit(parent) {
    setMinimumHeight(34);
    setFrame(false);
    setFont(FluentTheme::bodyFont());
    setTextMargins(10, 0, 10, 2);
    refreshPalette();
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, &FluentLineEdit::refreshPalette);
}

void FluentLineEdit::setPasswordToggleEnabled(bool enabled) {
    if (enabled && !m_eyeBtn) {
        setEchoMode(QLineEdit::Password);
        m_eyeBtn = new FluentButton({}, FluentButton::Subtle, this);
        m_eyeBtn->setCompact(true);
        m_eyeBtn->setIconGlyph(FluentIcon::Eye);
        m_eyeBtn->setFixedSize(26, 26);
        m_eyeBtn->setFocusPolicy(Qt::NoFocus);
        setTextMargins(10, 0, 34, 2);

        connect(m_eyeBtn, &QAbstractButton::clicked, this, [this]() {
            const bool hidden = (echoMode() == QLineEdit::Password);
            setEchoMode(hidden ? QLineEdit::Normal : QLineEdit::Password);
            m_eyeBtn->setIconGlyph(hidden ? FluentIcon::EyeOff : FluentIcon::Eye);
        });
    }
}

void FluentLineEdit::refreshPalette() {
    const auto& pal = FluentTheme::instance().palette();
    QPalette qp = palette();
    qp.setColor(QPalette::Base, Qt::transparent);
    qp.setColor(QPalette::Window, Qt::transparent);
    qp.setColor(QPalette::Text, pal.textPrimary);
    qp.setColor(QPalette::PlaceholderText, pal.textTertiary);
    qp.setColor(QPalette::Highlight, pal.accent);
    qp.setColor(QPalette::HighlightedText, pal.textOnAccent);
    setPalette(qp);
    setStyleSheet(QStringLiteral(
                      "QLineEdit { background: transparent; border: none; color: %1; selection-background-color: %2; selection-color: %3; }")
                      .arg(pal.textPrimary.name(QColor::HexArgb),
                           pal.accent.name(),
                           pal.textOnAccent.name()));
    update();
}

void FluentLineEdit::paintEvent(QPaintEvent* event) {
    if (m_eyeBtn) {
        m_eyeBtn->move(width() - m_eyeBtn->width() - 4, (height() - m_eyeBtn->height()) / 2);
    }

    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const auto& pal = FluentTheme::instance().palette();
    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);

    p.setPen(QPen(pal.controlStroke, 1.0));
    p.setBrush(hasFocus() ? (pal.dark ? QColor(30, 30, 30, 230) : QColor(255, 255, 255, 248)) : pal.controlBg);
    p.drawRoundedRect(r, 5.0, 5.0);

    // Bottom elevation / accent underline
    if (hasFocus()) {
        p.setPen(QPen(pal.accent, 2.0));
        p.drawLine(QPointF(r.left() + 4, r.bottom() - 0.5), QPointF(r.right() - 4, r.bottom() - 0.5));
    } else {
        p.setPen(QPen(pal.controlStrokeBottom, 1.0));
        p.drawLine(QPointF(r.left() + 4, r.bottom()), QPointF(r.right() - 4, r.bottom()));
    }
    p.end();

    QLineEdit::paintEvent(event);
}

// ==================== FluentComboBox ====================

FluentComboBox::FluentComboBox(QWidget* parent) : QComboBox(parent) {
    setMinimumHeight(34);
    setCursor(Qt::PointingHandCursor);
    setFont(FluentTheme::bodyFont());
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, qOverload<>(&QWidget::update));
}

void FluentComboBox::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const auto& pal = FluentTheme::instance().palette();
    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);

    p.setPen(QPen(pal.controlStroke, 1.0));
    p.setBrush(underMouse() ? pal.controlBgHover : pal.controlBg);
    p.drawRoundedRect(r, 5.0, 5.0);

    p.setPen(QPen(pal.controlStrokeBottom, 1.0));
    p.drawLine(QPointF(r.left() + 5, r.bottom()), QPointF(r.right() - 5, r.bottom()));

    p.setPen(pal.textPrimary);
    p.setFont(font());
    p.drawText(QRectF(12, 0, width() - 34, height()), Qt::AlignVCenter | Qt::AlignLeft, currentText());

    // Chevron down
    p.setFont(FluentTheme::iconFont(10));
    p.setPen(pal.textSecondary);
    p.drawText(QRectF(width() - 28, 0, 22, height()), Qt::AlignCenter, QString(QChar(0xE70D)));
}

// ==================== FluentSpinBox ====================

namespace {

class SpinStepButton : public QAbstractButton {
public:
    SpinStepButton(bool isUp, QWidget* parent) : QAbstractButton(parent), m_isUp(isUp) {
        setFocusPolicy(Qt::NoFocus);
        setCursor(Qt::PointingHandCursor);
        setAutoRepeat(true);
        setAutoRepeatDelay(350);
        setAutoRepeatInterval(60);
        setAttribute(Qt::WA_Hover, true);
    }

protected:
    void enterEvent(QEnterEvent*) override {
        m_hovered = true;
        update();
    }
    void leaveEvent(QEvent*) override {
        m_hovered = false;
        m_pressed = false;
        update();
    }
    void mousePressEvent(QMouseEvent* e) override {
        m_pressed = true;
        update();
        QAbstractButton::mousePressEvent(e);
    }
    void mouseReleaseEvent(QMouseEvent* e) override {
        m_pressed = false;
        update();
        QAbstractButton::mouseReleaseEvent(e);
    }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const auto& pal = FluentTheme::instance().palette();

        if (isEnabled() && (m_hovered || m_pressed)) {
            p.setPen(Qt::NoPen);
            p.setBrush(m_pressed ? pal.subtlePressed : pal.subtleHover);
            p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 3.0, 3.0);
        }

        const QColor fg = isEnabled() ? (m_hovered ? pal.textPrimary : pal.textSecondary) : pal.textDisabled;
        QPen pen(fg, 1.35, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);

        const QPointF c = QRectF(rect()).center();
        const qreal dx = 3.2;
        const qreal dy = 1.6;
        QPainterPath chevron;
        if (m_isUp) {
            chevron.moveTo(c.x() - dx, c.y() + dy);
            chevron.lineTo(c.x(), c.y() - dy);
            chevron.lineTo(c.x() + dx, c.y() + dy);
        } else {
            chevron.moveTo(c.x() - dx, c.y() - dy);
            chevron.lineTo(c.x(), c.y() + dy);
            chevron.lineTo(c.x() + dx, c.y() - dy);
        }
        p.drawPath(chevron);
    }

private:
    bool m_isUp = true;
    bool m_hovered = false;
    bool m_pressed = false;
};

} // namespace

FluentSpinBox::FluentSpinBox(QWidget* parent) : QSpinBox(parent) {
    setMinimumHeight(34);
    setFrame(false);
    setButtonSymbols(QAbstractSpinBox::NoButtons);
    setFont(FluentTheme::bodyFont());
    setAttribute(Qt::WA_Hover, true);
    setContentsMargins(0, 0, 26, 0);

    m_upBtn = new SpinStepButton(true, this);
    m_downBtn = new SpinStepButton(false, this);
    connect(m_upBtn, &QAbstractButton::clicked, this, &QSpinBox::stepUp);
    connect(m_downBtn, &QAbstractButton::clicked, this, &QSpinBox::stepDown);

    if (auto* le = lineEdit()) {
        le->setFrame(false);
        le->setTextMargins(8, 0, 2, 2);
        le->installEventFilter(this);
        connect(le, &QLineEdit::editingFinished, this, qOverload<>(&QWidget::update));
    }

    refreshPalette();
    layoutStepButtons();
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, &FluentSpinBox::refreshPalette);
}

QSize FluentSpinBox::sizeHint() const {
    QSize sz = QSpinBox::sizeHint();
    sz.setWidth(std::max(sz.width() + 34, 96));
    sz.setHeight(std::max(sz.height(), 34));
    return sz;
}

void FluentSpinBox::refreshPalette() {
    const auto& pal = FluentTheme::instance().palette();
    setStyleSheet(QStringLiteral("QSpinBox { background: transparent; border: none; padding: 0px; }"));
    if (auto* le = lineEdit()) {
        QPalette qp = le->palette();
        qp.setColor(QPalette::Base, Qt::transparent);
        qp.setColor(QPalette::Window, Qt::transparent);
        qp.setColor(QPalette::Text, pal.textPrimary);
        qp.setColor(QPalette::Highlight, pal.accent);
        qp.setColor(QPalette::HighlightedText, pal.textOnAccent);
        le->setPalette(qp);
        le->setStyleSheet(QStringLiteral(
                              "QLineEdit { background: transparent; border: none; color: %1; selection-background-color: %2; selection-color: %3; }")
                              .arg(pal.textPrimary.name(QColor::HexArgb),
                                   pal.accent.name(),
                                   pal.textOnAccent.name()));
    }
    if (m_upBtn) m_upBtn->update();
    if (m_downBtn) m_downBtn->update();
    update();
}

void FluentSpinBox::layoutStepButtons() {
    if (!m_upBtn || !m_downBtn) return;
    constexpr int btnW = 22;
    constexpr int rightPad = 4;
    constexpr int vPad = 3;
    constexpr int gap = 1;
    const int availH = std::max(20, height() - vPad * 2 - gap);
    const int upH = availH / 2;
    const int downH = availH - upH;
    const int x = width() - btnW - rightPad;

    m_upBtn->setGeometry(x, vPad, btnW, upH);
    m_downBtn->setGeometry(x, vPad + upH + gap, btnW, downH);

    if (auto* le = lineEdit()) {
        le->setGeometry(2, 1, std::max(10, x - 4), std::max(10, height() - 3));
    }
}

void FluentSpinBox::resizeEvent(QResizeEvent* event) {
    QSpinBox::resizeEvent(event);
    layoutStepButtons();
}

void FluentSpinBox::enterEvent(QEnterEvent* event) {
    m_hovered = true;
    update();
    QSpinBox::enterEvent(event);
}

void FluentSpinBox::leaveEvent(QEvent* event) {
    m_hovered = false;
    update();
    QSpinBox::leaveEvent(event);
}

void FluentSpinBox::changeEvent(QEvent* event) {
    QSpinBox::changeEvent(event);
    if (event && event->type() == QEvent::EnabledChange) {
        if (m_upBtn) m_upBtn->setEnabled(isEnabled());
        if (m_downBtn) m_downBtn->setEnabled(isEnabled());
        update();
    }
}

bool FluentSpinBox::eventFilter(QObject* watched, QEvent* event) {
    if (watched == lineEdit() && event) {
        const auto t = event->type();
        if (t == QEvent::FocusIn || t == QEvent::FocusOut) {
            update();
        }
    }
    return QSpinBox::eventFilter(watched, event);
}

void FluentSpinBox::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const auto& pal = FluentTheme::instance().palette();
    const bool focused = hasFocus() || (lineEdit() && lineEdit()->hasFocus());
    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);

    QColor bg = pal.controlBg;
    if (focused) {
        bg = pal.dark ? QColor(30, 30, 30, 230) : QColor(255, 255, 255, 248);
    } else if (m_hovered) {
        bg = pal.controlBgHover;
    }

    p.setPen(QPen(pal.controlStroke, 1.0));
    p.setBrush(bg);
    p.drawRoundedRect(r, 5.0, 5.0);

    // Subtle bottom bevel or WinUI 3 focus accent underline
    if (focused) {
        p.setPen(QPen(pal.accent, 2.0));
        p.drawLine(QPointF(r.left() + 4, r.bottom() - 0.5), QPointF(r.right() - 4, r.bottom() - 0.5));
    } else {
        p.setPen(QPen(pal.controlStrokeBottom, 1.0));
        p.drawLine(QPointF(r.left() + 4, r.bottom()), QPointF(r.right() - 4, r.bottom()));
    }
}

// ==================== FluentBadge ====================

FluentBadge::FluentBadge(const QString& text, Tone tone, QWidget* parent)
    : QWidget(parent), m_text(text), m_tone(tone) {
    setFont(FluentTheme::captionFont());
    setFixedHeight(24);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, qOverload<>(&QWidget::update));
}

void FluentBadge::setText(const QString& text) {
    m_text = text;
    updateGeometry();
    update();
}

void FluentBadge::setTone(Tone tone) {
    m_tone = tone;
    update();
}

QSize FluentBadge::sizeHint() const {
    const QFontMetrics fm(font());
    const int dotW = m_showDot ? 12 : 0;
    return QSize(fm.horizontalAdvance(m_text) + 18 + dotW, 24);
}

void FluentBadge::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const auto& pal = FluentTheme::instance().palette();

    QColor bg = pal.controlBg;
    QColor fg = pal.textSecondary;
    switch (m_tone) {
        case Accent:
            bg = QColor(pal.accent.red(), pal.accent.green(), pal.accent.blue(), pal.dark ? 52 : 34);
            fg = pal.accentText;
            break;
        case Success:
            bg = pal.successBg;
            fg = pal.success;
            break;
        case Warning:
            bg = pal.warningBg;
            fg = pal.warning;
            break;
        case Danger:
            bg = pal.dangerBg;
            fg = pal.danger;
            break;
        case Neutral:
        default:
            break;
    }

    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    p.setPen(Qt::NoPen);
    p.setBrush(bg);
    p.drawRoundedRect(r, r.height() / 2.0, r.height() / 2.0);

    qreal textLeft = 9.0;
    if (m_showDot) {
        p.setBrush(fg);
        p.drawEllipse(QPointF(12.0, height() / 2.0), 3.5, 3.5);
        textLeft = 20.0;
    }

    QFont f = font();
    f.setWeight(QFont::DemiBold);
    p.setFont(f);
    p.setPen(fg);
    p.drawText(QRectF(textLeft, 0, width() - textLeft - 6, height()), Qt::AlignVCenter | Qt::AlignLeft, m_text);
}

// ==================== FluentNavButton ====================

FluentNavButton::FluentNavButton(QChar iconGlyph, const QString& label, QWidget* parent)
    : QAbstractButton(parent), m_glyph(iconGlyph) {
    setText(label);
    setCheckable(true);
    setCursor(Qt::PointingHandCursor);
    setFixedHeight(40);
    setFont(FluentTheme::bodyFont());
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, qOverload<>(&QWidget::update));
}

void FluentNavButton::setBadgeCount(int count) {
    m_badgeCount = count;
    update();
}

void FluentNavButton::enterEvent(QEnterEvent*) {
    m_hovered = true;
    update();
}

void FluentNavButton::leaveEvent(QEvent*) {
    m_hovered = false;
    update();
}

void FluentNavButton::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const auto& pal = FluentTheme::instance().palette();
    const QRectF r = QRectF(rect()).adjusted(4, 2, -4, -2);

    if (isChecked() || m_hovered) {
        p.setPen(Qt::NoPen);
        p.setBrush(isChecked() ? pal.subtleHover : QColor(pal.subtleHover.red(), pal.subtleHover.green(), pal.subtleHover.blue(), pal.subtleHover.alpha() * 3 / 4));
        p.drawRoundedRect(r, 6.0, 6.0);
    }

    // Authentic WinUI 3 vertical accent indicator pill
    if (isChecked()) {
        p.setPen(Qt::NoPen);
        p.setBrush(pal.accent);
        p.drawRoundedRect(QRectF(r.left() + 1, r.center().y() - 8.5, 3.2, 17.0), 1.6, 1.6);
    }

    p.setPen(isChecked() ? pal.accentText : pal.textPrimary);
    p.setFont(FluentTheme::iconFont(16));
    p.drawText(QRectF(r.left() + 12, r.top(), 24, r.height()), Qt::AlignCenter, QString(m_glyph));

    QFont tf = font();
    tf.setWeight(isChecked() ? QFont::DemiBold : QFont::Normal);
    p.setFont(tf);
    p.setPen(pal.textPrimary);
    p.drawText(QRectF(r.left() + 44, r.top(), r.width() - 74, r.height()), Qt::AlignVCenter | Qt::AlignLeft, text());

    if (m_badgeCount > 0) {
        const QString num = QString::number(m_badgeCount);
        const QRectF br(r.right() - 28, r.center().y() - 9, 20, 18);
        p.setPen(Qt::NoPen);
        p.setBrush(pal.accent);
        p.drawRoundedRect(br, 9.0, 9.0);
        p.setPen(pal.textOnAccent);
        p.setFont(FluentTheme::captionFont());
        p.drawText(br, Qt::AlignCenter, num);
    }
}

// ==================== FluentSettingRow ====================

FluentSettingRow::FluentSettingRow(QChar iconGlyph,
                                   const QString& title,
                                   const QString& description,
                                   QWidget* rightControl,
                                   QWidget* parent)
    : FluentCard(parent) {
    auto* lay = new QHBoxLayout(this);
    lay->setContentsMargins(16, 13, 16, 13);
    lay->setSpacing(14);

    m_iconLabel = new QLabel(QString(iconGlyph), this);
    m_iconLabel->setFont(FluentTheme::iconFont(18));
    m_iconLabel->setFixedWidth(26);
    m_iconLabel->setAlignment(Qt::AlignCenter);
    lay->addWidget(m_iconLabel);

    auto* textCol = new QVBoxLayout();
    textCol->setSpacing(2);
    m_titleLabel = new QLabel(title, this);
    m_titleLabel->setFont(FluentTheme::bodyStrongFont());
    m_descLabel = new QLabel(description, this);
    m_descLabel->setFont(FluentTheme::captionFont());
    m_descLabel->setWordWrap(true);
    textCol->addWidget(m_titleLabel);
    if (!description.isEmpty()) {
        textCol->addWidget(m_descLabel);
    } else {
        m_descLabel->hide();
    }
    lay->addLayout(textCol, 1);

    if (rightControl) {
        lay->addWidget(rightControl, 0, Qt::AlignRight | Qt::AlignVCenter);
    }

    auto refreshColors = [this]() {
        const auto& pal = FluentTheme::instance().palette();
        m_iconLabel->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textPrimary.name(QColor::HexArgb)));
        m_titleLabel->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textPrimary.name(QColor::HexArgb)));
        m_descLabel->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textSecondary.name(QColor::HexArgb)));
    };
    refreshColors();
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, refreshColors);
}

void FluentSettingRow::setDescription(const QString& desc) {
    m_descLabel->setText(desc);
    m_descLabel->setVisible(!desc.isEmpty());
}

// ==================== FluentToast ====================

FluentToast::FluentToast(QWidget* parent, const QString& text, Level level)
    : QWidget(parent), m_text(text), m_level(level) {
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_DeleteOnClose);
    setFont(FluentTheme::bodyFont());

    const QFontMetrics fm(font());
    const int w = std::clamp(fm.horizontalAdvance(text) + 64, 200, 480);
    resize(w, 42);
}

void FluentToast::showMessage(QWidget* parentWindow, const QString& text, Level level, int durationMs) {
    if (!parentWindow) return;
    auto* toast = new FluentToast(parentWindow, text, level);
    const int x = (parentWindow->width() - toast->width()) / 2;
    const int y = parentWindow->height() - toast->height() - 24;
    toast->move(std::max(12, x), std::max(54, y));
    toast->show();
    toast->raise();
    QTimer::singleShot(durationMs, toast, &QWidget::close);
}

void FluentToast::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const auto& pal = FluentTheme::instance().palette();

    QColor bg = pal.dark ? QColor(0x2D, 0x2D, 0x2D, 245) : QColor(0xFF, 0xFF, 0xFF, 248);
    QColor iconColor = pal.accent;
    QChar glyph = FluentIcon::Info;
    switch (m_level) {
        case Success: iconColor = pal.success; glyph = FluentIcon::CheckMark; break;
        case Warning: iconColor = pal.warning; glyph = FluentIcon::Info; break;
        case Error:   iconColor = pal.danger;  glyph = FluentIcon::Cancel; break;
        case Info:
        default: break;
    }

    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    p.setPen(QPen(pal.cardStroke, 1.0));
    p.setBrush(bg);
    p.drawRoundedRect(r, 8.0, 8.0);

    p.setPen(iconColor);
    p.setFont(FluentTheme::iconFont(15));
    p.drawText(QRectF(12, 0, 22, height()), Qt::AlignCenter, QString(glyph));

    p.setPen(pal.textPrimary);
    p.setFont(font());
    p.drawText(QRectF(40, 0, width() - 52, height()), Qt::AlignVCenter | Qt::AlignLeft, m_text);
}

} // namespace nyandesk::ui
