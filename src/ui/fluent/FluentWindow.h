#pragma once

#include "ui/fluent/FluentWidgets.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QStackedWidget>
#include <QVBoxLayout>
#include <QVector>
#include <QWidget>

namespace nyandesk::ui {

// Frameless Windows 11 Mica Main Window with TitleBar + Fluent NavigationView
class FluentWindow : public QWidget {
    Q_OBJECT
public:
    explicit FluentWindow(const QString& title, QWidget* parent = nullptr);

    FluentNavButton* addNavPage(QChar iconGlyph, const QString& title, QWidget* page, bool bottomSection = false);
    void selectPage(int index);

    FluentBadge* titleStatusBadge() const { return m_statusBadge; }
    void addTitleBarAction(QWidget* widget);
    void refreshWin11Backdrop();

protected:
    bool event(QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result) override;
    void changeEvent(QEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    void updateMaximizeIcon();
    void applyThemeColors();

    QWidget* m_titleBar = nullptr;
    QHBoxLayout* m_titleBarLayout = nullptr;
    QLabel* m_titleLabel = nullptr;
    FluentBadge* m_statusBadge = nullptr;
    FluentButton* m_themeBtn = nullptr;
    QAbstractButton* m_minBtn = nullptr;
    QAbstractButton* m_maxBtn = nullptr;
    QAbstractButton* m_closeBtn = nullptr;

    QWidget* m_navRail = nullptr;
    QVBoxLayout* m_navTopLayout = nullptr;
    QVBoxLayout* m_navBottomLayout = nullptr;
    QWidget* m_contentHost = nullptr;
    QStackedWidget* m_stack = nullptr;
    QVector<FluentNavButton*> m_navButtons;
    bool m_nativeInitDone = false;
};

} // namespace nyandesk::ui
