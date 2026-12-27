// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/mainwindowkeeper.h>

#include <qt/guiutil.h>

#include <QEvent>
#include <QGuiApplication>
#include <QPoint>
#include <QScreen>
#include <QSettings>
#include <QSize>
#include <QString>
#include <QVariant>
#include <QVariantMap>

#include <chrono>
#include <utility>

namespace {

//! How long a new rectangle must stand before it is taken. The state that goes
//! with it can be reported after it.
constexpr std::chrono::milliseconds SETTLE_TIME{300};
//! About the height of a title bar.
constexpr int TITLE_BAR_HEIGHT = 30;
//! The part of the title bar that must be on a screen for the user to move the
//! window by.
constexpr QSize REACHABLE_PART{100, 15};

const QString KEY_POSITION = QStringLiteral("position");
const QString KEY_SIZE = QStringLiteral("size");
const QString KEY_MAXIMIZED = QStringLiteral("maximized");

QString SettingsKey()
{
    return GUIUtil::nodeSettingsKey(QStringLiteral("QmlMainWindowGeometry"));
}

//! The first screen that shows enough of the title bar above `rect`, or null.
const QScreen* ReachableOn(const QRect& rect)
{
    const QRect title_bar(rect.x(), rect.y() - TITLE_BAR_HEIGHT, rect.width(), TITLE_BAR_HEIGHT);
    for (const QScreen* screen : QGuiApplication::screens()) {
        const QRect part = title_bar & screen->availableGeometry();
        if (part.width() >= REACHABLE_PART.width() && part.height() >= REACHABLE_PART.height()) return screen;
    }
    return nullptr;
}

//! Whether enough of the window itself is on a screen to use it. Not every
//! window manager draws a title bar above it.
bool PartlyOnScreen(const QRect& rect)
{
    for (const QScreen* screen : QGuiApplication::screens()) {
        const QRect part = rect & screen->availableGeometry();
        if (part.width() >= REACHABLE_PART.width() && part.height() >= REACHABLE_PART.height()) return true;
    }
    return false;
}

} // namespace

MainWindowKeeper::MainWindowKeeper()
    : QObject(nullptr)
{
    setTopLevelProbe({});
    m_settle_timer.setSingleShot(true);
    m_settle_timer.setInterval(SETTLE_TIME);
    connect(&m_settle_timer, &QTimer::timeout, this, &MainWindowKeeper::sample);
}

void MainWindowKeeper::prepareWindow(QWindow* window)
{
    if (!window || m_window) return;
    m_window = window;

    QVariantMap stored;
    if (m_settings_ready) stored = QSettings().value(SettingsKey()).toMap();
    QSize size = stored.value(KEY_SIZE).toSize();
    if (size.isValid()) {
        const QVariant position = stored.value(KEY_POSITION);
        const QScreen* const reachable = position.isValid() ? ReachableOn(QRect(position.toPoint(), size)) : nullptr;
        const QScreen* const screen = reachable ? reachable : window->screen();
        if (screen) size = size.boundedTo(screen->availableSize());
        size = size.expandedTo(window->minimumSize());
        if (reachable) {
            window->setGeometry(QRect(position.toPoint(), size));
        } else {
            window->resize(size);
        }
        // A run that stays maximized or minimized never shows it.
        m_normal_geometry = window->geometry();
    }
    // Created in the normal state and only then maximized, so that the platform
    // knows the rectangle to go back to.
    window->create();
    if (stored.value(KEY_MAXIMIZED).toBool()) window->setWindowStates(Qt::WindowMaximized);
    m_states = window->windowStates();
    window->installEventFilter(this);
}

void MainWindowKeeper::minimizeWindow()
{
    if (m_window) m_window->setWindowStates(m_window->windowStates() | Qt::WindowMinimized);
}

void MainWindowKeeper::restoreWindow()
{
    if (!m_window) return;
    const bool hidden = !m_window->isVisible();
    const Qt::WindowStates states = (hidden ? m_states : m_window->windowStates()) & ~Qt::WindowMinimized;
    if (hidden && QGuiApplication::platformName() == QLatin1String("xcb")) {
        // The window manager forgets a hidden window's place, and Qt names one
        // only after a setGeometry(): a move by the user does not count.
        if (m_normal_geometry.isValid()) {
            QRect rect = m_normal_geometry;
            const QScreen* const screen = m_window->screen();
            if (screen && !PartlyOnScreen(rect)) rect.moveTopLeft(screen->availableGeometry().topLeft() + QPoint(50, 50));
            m_window->setGeometry(rect);
            // Qt writes the place at the next show, which is too late for a
            // window that was hidden while minimized: with openbox it came back
            // elsewhere, or minimized. Any new base size writes it now, and the
            // value has no other effect: the window has no size increment.
            m_window->setBaseSize(m_window->baseSize().isEmpty() ? QSize(1, 1) : QSize());
        }
        // An earlier minimizeWindow() leaves the X11 hint that the window starts
        // minimized, and Qt rewrites it only when the state changes, so make
        // sure that it does.
        if (m_window->windowStates() == states) m_window->setWindowStates(states ^ Qt::WindowMaximized);
    }
    // Not show() or showNormal(): they clear the maximized state.
    m_window->setWindowStates(states);
    m_window->setVisible(true);
}

bool MainWindowKeeper::covered() const
{
    const int right = m_window->width() - 1;
    const int bottom = m_window->height() - 1;
    for (const QPoint& point : {QPoint(0, 0), QPoint(right, 0), QPoint(0, bottom), QPoint(right, bottom),
                                QPoint(m_window->width() / 2, m_window->height() / 2)}) {
        if (m_top_level_at(m_window->mapToGlobal(point)) != m_window) return true;
    }
    return false;
}

bool MainWindowKeeper::toggleWindow()
{
    if (!m_window || !m_window->isVisible() || (m_window->windowStates() & Qt::WindowMinimized)) return false;
    if (QGuiApplication::modalWindow() || covered()) return false;
    // Not minimized first: on X11 it could then come back minimized.
    m_window->hide();
    return true;
}

void MainWindowKeeper::setTopLevelProbe(std::function<QWindow*(const QPoint&)> probe)
{
    if (probe) {
        m_top_level_at = std::move(probe);
    } else {
        m_top_level_at = &QGuiApplication::topLevelAt;
    }
}

void MainWindowKeeper::sample()
{
    m_settle_timer.stop();
    if (!m_window) return;
    m_states = m_window->windowStates();
    if (m_states == Qt::WindowNoState) m_normal_geometry = m_window->geometry();
}

void MainWindowKeeper::save()
{
    if (!m_window) return;
    if (m_window->isVisible()) sample();
    if (!m_settings_ready) return;
    const bool maximized = m_states.testFlag(Qt::WindowMaximized);
    QVariantMap stored;
    stored.insert(KEY_MAXIMIZED, maximized);
    if (m_normal_geometry.isValid()) {
        QPoint position = m_normal_geometry.topLeft();
        // Maximized, and its normal place is on another screen or has its center past an edge.
        const QScreen* const screen = m_window->screen();
        if (maximized && screen && !screen->geometry().contains(m_normal_geometry.center())) {
            position = screen->availableGeometry().topLeft() + QPoint(50, 50);
        }
        stored.insert(KEY_SIZE, m_normal_geometry.size());
        // On Wayland a program does not learn where its window is.
        if (!QGuiApplication::platformName().startsWith(QLatin1String("wayland"))) stored.insert(KEY_POSITION, position);
    }
    QSettings().setValue(SettingsKey(), stored);
}

bool MainWindowKeeper::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_window) {
        if (event->type() == QEvent::Hide) {
            // Now: on X11 a hidden window loses its state soon after. An
            // accepted close hides the window too.
            sample();
        } else if ((event->type() == QEvent::Move || event->type() == QEvent::Resize) && m_window->isVisible()) {
            // Later: on Windows Qt reports a maximized window's rectangle before
            // its state.
            m_settle_timer.start();
        }
    }
    return QObject::eventFilter(watched, event);
}
