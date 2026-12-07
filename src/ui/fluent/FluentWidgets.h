#pragma once

#include "ui/fluent/FluentTheme.h"

#include <QAbstractButton>
#include <QComboBox>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QSlider>
#include <QSpinBox>
#include <QTimer>
#include <QVariantAnimation>
#include <QWidget>

namespace nyandesk::ui {

// Elevated Win11 Fluent Card container
class FluentCard : public QWidget {
    Q_OBJECT
public:
    explicit FluentCard(QWidget* parent = nullptr);

    void setClickable(bool clickable);
    void setCornerRadius(int radius) { m_radius = radius; update(); }

signals:
    void clicked();

protected:
    void paintEvent(QPaintEvent* event) override;
    void enterEvent(QEnterEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;

private:
    bool m_clickable = false;
    bool m_hovered = false;
    bool m_pressed = false;
    int m_radius = 8;
};

// Authentic WinUI 3 painted Button
class FluentButton : public QAbstractButton {
    Q_OBJECT
public:
    enum Variant {
        Standard,
        Primary,
        Subtle,
        Danger,
    };

    explicit FluentButton(const QString& text = {}, Variant variant = Standard, QWidget* parent = nullptr);

    void setVariant(Variant v) { m_variant = v; update(); }
    void setIconGlyph(QChar glyph) { m_glyph = glyph; updateGeometry(); update(); }
    void setCompact(bool compact);

    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;
    void enterEvent(QEnterEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;

private:
    Variant m_variant = Standard;
    QChar m_glyph;
    bool m_compact = false;
    bool m_hovered = false;
    bool m_pressed = false;
    qreal m_hoverProgress = 0.0;
    QVariantAnimation* m_anim = nullptr;
};

// Authentic WinUI 3 ToggleSwitch with animated sliding knob
class FluentToggleSwitch : public QAbstractButton {
    Q_OBJECT
public:
    explicit FluentToggleSwitch(QWidget* parent = nullptr);
    QSize sizeHint() const override { return QSize(44, 22); }

protected:
    void paintEvent(QPaintEvent* event) override;
    void enterEvent(QEnterEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void nextCheckState() override;

private:
    bool m_hovered = false;
    qreal m_pos = 0.0;
    QVariantAnimation* m_anim = nullptr;
};

// Authentic WinUI 3 LineEdit with bottom accent focus underline
class FluentLineEdit : public QLineEdit {
    Q_OBJECT
public:
    explicit FluentLineEdit(QWidget* parent = nullptr);
    void setPasswordToggleEnabled(bool enabled);

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    void refreshPalette();
    FluentButton* m_eyeBtn = nullptr;
};

// Authentic WinUI 3 ComboBox
class FluentComboBox : public QComboBox {
    Q_OBJECT
public:
    explicit FluentComboBox(QWidget* parent = nullptr);

protected:
    void paintEvent(QPaintEvent* event) override;
};

// Authentic WinUI 3 NumberBox / SpinBox with custom vertical Fluent chevron steppers
class FluentSpinBox : public QSpinBox {
    Q_OBJECT
public:
    explicit FluentSpinBox(QWidget* parent = nullptr);
    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void enterEvent(QEnterEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void changeEvent(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void refreshPalette();
    void layoutStepButtons();

    QAbstractButton* m_upBtn = nullptr;
    QAbstractButton* m_downBtn = nullptr;
    bool m_hovered = false;
};

// Win11 Status Pill Badge
class FluentBadge : public QWidget {
    Q_OBJECT
public:
    enum Tone {
        Neutral,
        Accent,
        Success,
        Warning,
        Danger,
    };

    explicit FluentBadge(const QString& text = {}, Tone tone = Neutral, QWidget* parent = nullptr);

    void setText(const QString& text);
    void setTone(Tone tone);
    void setShowDot(bool show) { m_showDot = show; updateGeometry(); update(); }

    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    QString m_text;
    Tone m_tone = Neutral;
    bool m_showDot = false;
};

// WinUI 3 NavigationView Sidebar Item with animated left accent indicator
class FluentNavButton : public QAbstractButton {
    Q_OBJECT
public:
    explicit FluentNavButton(QChar iconGlyph, const QString& label, QWidget* parent = nullptr);

    void setBadgeCount(int count);
    QSize sizeHint() const override { return QSize(200, 40); }

protected:
    void paintEvent(QPaintEvent* event) override;
    void enterEvent(QEnterEvent* event) override;
    void leaveEvent(QEvent* event) override;

private:
    QChar m_glyph;
    bool m_hovered = false;
    int m_badgeCount = 0;
};

// Reusable Windows 11 Settings Card Row
class FluentSettingRow : public FluentCard {
    Q_OBJECT
public:
    FluentSettingRow(QChar iconGlyph,
                     const QString& title,
                     const QString& description,
                     QWidget* rightControl,
                     QWidget* parent = nullptr);

    void setDescription(const QString& desc);

private:
    QLabel* m_iconLabel = nullptr;
    QLabel* m_titleLabel = nullptr;
    QLabel* m_descLabel = nullptr;
};

// Non-intrusive Fluent floating Toast / InfoBar
class FluentToast : public QWidget {
    Q_OBJECT
public:
    enum Level {
        Info,
        Success,
        Warning,
        Error,
    };

    static void showMessage(QWidget* parentWindow, const QString& text, Level level = Info, int durationMs = 2600);

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    explicit FluentToast(QWidget* parent, const QString& text, Level level);

    QString m_text;
    Level m_level = Info;
};

} // namespace nyandesk::ui
