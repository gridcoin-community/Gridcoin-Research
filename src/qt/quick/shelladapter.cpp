// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/shelladapter.h>

#include <qt/guifrontend.h>
#include <qt/quick/mainwindowkeeper.h>
#include <qt/quick/qmlprovider.h>

#include <QGuiApplication>
#include <QJSEngine>
#include <QSystemTrayIcon>
#include <QWindow>
#include <QtGlobal>

#include <utility>

ShellAdapter::ShellAdapter(GuiFrontEnd& frontend, int marker)
    : QObject(nullptr), m_frontend(&frontend), m_marker(marker)
{
}

ShellAdapter* ShellAdapter::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("ShellAdapter::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->shell(), QJSEngine::CppOwnership);
    return &provider->shell();
}

bool ShellAdapter::userQuit()
{
    if (m_user_quit) return m_user_quit();
    m_frontend->requestQuit();
    return true;
}

void ShellAdapter::requestQuit()
{
    userQuit();
}

bool ShellAdapter::requestClose()
{
    if (m_quit_requested) return true;
    if (m_minimize_on_close && m_tray_available()) {
        if (m_mac_close_rule || m_minimize_to_tray) {
            // Hidden without being minimized first: on X11 the window could
            // then come back from the tray minimized.
            emit hideToTrayRequested();
        } else {
            emit minimizeRequested();
        }
        return false;
    }
    return requestExit();
}

bool ShellAdapter::requestExit()
{
    if (m_quit_requested) return true;
    if (m_confirm_on_close && !m_mac_close_rule && !m_quit_pending) {
        m_exit_question_open = true;
        emit exitConfirmationRequested();
        return false;
    }
    return userQuit();
}

void ShellAdapter::answerExitConfirmation(bool yes)
{
    if (!m_exit_question_open) return;
    closeExitQuestion();
    if (yes) userQuit();
}

void ShellAdapter::closeExitQuestion()
{
    if (!m_exit_question_open) return;
    m_exit_question_open = false;
    emit exitConfirmationClosed();
}

bool ShellAdapter::hidesWhenMinimized() const
{
    return !m_quit_requested && !m_mac_close_rule && m_minimize_to_tray && m_tray_available();
}

bool ShellAdapter::raiseModalWindow()
{
    QWindow* const window = QGuiApplication::modalWindow();
    if (!window) return false;
    // Raising and activating does not restore a minimized window on Windows. A
    // maximized one stays maximized.
    if (window->windowStates() & Qt::WindowMinimized) {
        window->setWindowStates(window->windowStates() & ~Qt::WindowMinimized);
    }
    window->raise();
    QWindow* top = window;
    for (QWindow* const dialog : QGuiApplication::topLevelWindows()) {
        if (dialog->transientParent() != window || !dialog->isVisible() || dialog->type() != Qt::Dialog) continue;
        dialog->raise();
        top = dialog;
    }
    top->requestActivate();
    return true;
}

void ShellAdapter::prepareWindow(QWindow* window)
{
    if (m_window_keeper) m_window_keeper->prepareWindow(window);
}

void ShellAdapter::minimizeWindow()
{
    if (m_window_keeper) m_window_keeper->minimizeWindow();
}

void ShellAdapter::restoreWindow()
{
    if (m_window_keeper) m_window_keeper->restoreWindow();
}

void ShellAdapter::setShown(bool shown)
{
    if (m_shown == shown) return;
    m_shown = shown;
    emit shownChanged();
}

void ShellAdapter::setStartMinimized(bool minimized)
{
    if (m_start_minimized == minimized) return;
    m_start_minimized = minimized;
    emit startMinimizedChanged();
}

void ShellAdapter::setQuitRequested()
{
    if (m_quit_requested) return;
    m_quit_requested = true;
    emit quitRequestedChanged();
    closeExitQuestion();
}

void ShellAdapter::setQuitPending(bool pending)
{
    m_quit_pending = pending;
    if (pending) closeExitQuestion();
}

void ShellAdapter::setWindowOptions(bool minimize_to_tray, bool minimize_on_close, bool confirm_on_close)
{
    m_minimize_to_tray = minimize_to_tray;
    m_minimize_on_close = minimize_on_close;
    m_confirm_on_close = confirm_on_close;
}

void ShellAdapter::setTrayAvailableProbe(std::function<bool()> probe)
{
    if (probe) {
        m_tray_available = std::move(probe);
    } else {
        m_tray_available = &QSystemTrayIcon::isSystemTrayAvailable;
    }
}

void ShellAdapter::setUserQuit(std::function<bool()> user_quit)
{
    m_user_quit = std::move(user_quit);
}

void ShellAdapter::setWindowKeeper(MainWindowKeeper* keeper)
{
    m_window_keeper = keeper;
}

void ShellAdapter::setIpcInfo(const GuiIpcInfo& info)
{
    m_ipc = info;
    emit ipcInfoChanged();
}

void ShellAdapter::notifyCoreMessage(const QString& caption, const QString& message, bool modal)
{
    emit coreMessage(caption, message, modal);
}

void ShellAdapter::notifyUpdateAvailable(const QString& caption, const QString& version, int update_version,
                                         const QString& message)
{
    emit updateAvailable(caption, version, update_version, message);
}

void ShellAdapter::notifyBuildMismatch(const QString& gui_commit, const QString& node_commit)
{
    emit buildMismatchWarning(gui_commit, node_commit);
}

void ShellAdapter::notifyShowMain(bool minimized)
{
    emit showMainRequested(minimized);
}

void ShellAdapter::notifyHideMain()
{
    emit hideMainRequested();
}
