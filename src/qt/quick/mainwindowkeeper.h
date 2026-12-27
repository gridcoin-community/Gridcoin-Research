// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_MAINWINDOWKEEPER_H
#define BITCOIN_QT_QUICK_MAINWINDOWKEEPER_H

#include <QObject>
#include <QPoint>
#include <QPointer>
#include <QRect>
#include <QTimer>
#include <QWindow>

#include <functional>

class QEvent;

//! Keeps the QML main window's position, size and maximized state across runs
//! and across a minimize or a hide. QmlFrontEnd owns it; QML reaches it through
//! `Shell`.
class MainWindowKeeper : public QObject
{
    Q_OBJECT

public:
    MainWindowKeeper();

    //! Whether the settings may be read and written. Off until the models are
    //! attached: looking up the settings key creates the data directory.
    void setSettingsReady(bool ready) { m_settings_ready = ready; }

    //! Gives the main window its saved position, size and state and follows it
    //! from then on. Called before the window is first shown; a second window is
    //! ignored. The functions below act on this window.
    void prepareWindow(QWindow* window);
    void minimizeWindow();
    //! Shows the window, un-minimized.
    void restoreWindow();
    //! A click on the tray icon, as BitcoinGUI::showNormalIfMinimized(true)
    //! takes it. Hides the window and returns true when the user has all of it
    //! in view. Returns false, and changes nothing, when it is hidden, minimized
    //! or covered, or while a modal window is open: the caller then shows it.
    bool toggleWindow();
    //! Replaces the question which window of this program is on top at a point
    //! of the screen, null for none (the default is
    //! QGuiApplication::topLevelAt()); an empty function restores the default.
    void setTopLevelProbe(std::function<QWindow*(const QPoint&)> probe);
    //! Stores the window's state for the next run.
    void save();

    //! The rectangle of the window's normal state; invalid when not known.
    QRect normalGeometry() const { return m_normal_geometry; }

    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void sample();
    //! GUIUtil::isObscured() for the window: whether it is not the one on top at
    //! one of its four corners or in its middle.
    bool covered() const;

    QPointer<QWindow> m_window;
    QRect m_normal_geometry;
    Qt::WindowStates m_states; //!< As last sampled; the state to go back to while the window is hidden.
    QTimer m_settle_timer;
    std::function<QWindow*(const QPoint&)> m_top_level_at; //!< See setTopLevelProbe(); never empty.
    bool m_settings_ready{false};
};

#endif // BITCOIN_QT_QUICK_MAINWINDOWKEEPER_H
