// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/shelladapter.h>

#include <clientversion.h>
#include <qt/guifrontend.h>
#include <qt/guilog.h>
#include <qt/quick/mainwindowkeeper.h>
#include <qt/quick/qmlprovider.h>

#include <QCoreApplication>
#include <QDesktopServices>
#include <QGuiApplication>
#include <QJSEngine>
#include <QString>
#include <QSystemTrayIcon>
#include <QUrl>
#include <QWindow>
#include <QtGlobal>

#include <utility>

namespace {

//! BitcoinGUI's addresses, or an empty text for a number that is no Link.
QString LinkAddress(ShellAdapter::Link link)
{
    switch (link) {
    case ShellAdapter::BlockExplorer:
        return QStringLiteral("https://www.gridcoinstats.eu/block#pk_campaign=GridcoinWallet&pk_kwd=") +
               QString::fromStdString(FormatFullVersion());
    case ShellAdapter::Exchange:
        return QStringLiteral("https://gridcoin.us/exchange.htm#GridcoinWallet");
    case ShellAdapter::BoincStatistics:
        return QStringLiteral("https://boincstats.com/en/stats/-1/team/detail/118094994/overview");
    case ShellAdapter::Chat:
        return QStringLiteral("https://gridcoin.us/contact.htm#GridcoinWallet");
    case ShellAdapter::Website:
        return QStringLiteral("https://www.gridcoin.us#GridcoinWallet");
    case ShellAdapter::Boinc:
        return QStringLiteral("https://boinc.berkeley.edu");
    case ShellAdapter::Wiki:
        return QStringLiteral("https://gridcoin.us/wiki/");
    case ShellAdapter::Faq:
        return QStringLiteral("https://gridcoin.us/wiki/faq.html");
    case ShellAdapter::Guides:
        return QStringLiteral("https://gridcoin.us/guides/");
    }
    return QString();
}

//! BitcoinGUI's texts for a reset in the split build.
QString ResetTitle()
{
    return QCoreApplication::translate("BitcoinGUI", "Reset blockchain data");
}

QString ResetMultiprocessText()
{
    return QCoreApplication::translate("BitcoinGUI", "This is not available in multiprocess mode. The blockchain data belongs to the separate Gridcoin core process, which keeps running when this window closes. Stop the core and reset its data directly.");
}

//! A quit is held or on its way. A held one is remembered and made later, so the
//! text does not say to try again.
QString NoResetText()
{
    return QCoreApplication::translate("Shell", "No reset was made. The wallet may close when the operation ends.");
}

} // namespace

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

QString ShellAdapter::resetRefusal() const
{
    // The data belongs to the core, which goes on running.
    if (m_ipc.active) return ResetMultiprocessText();
    if (m_quit_requested || m_quit_pending) return NoResetText();
    if (!m_reset_refusal || !m_request_reset) return NoResetText();
    return m_reset_refusal();
}

void ShellAdapter::refuseReset(const QString& reason)
{
    closeResetQuestion();
    GUILogPrintf("Shell: blockchain reset refused: %s", reason.toStdString());
    // Modal, so that it is not shown under the modal window of the operation it
    // names.
    notifyCoreMessage(ResetTitle(), reason, /*modal=*/true);
}

void ShellAdapter::requestBlockchainReset()
{
    // A quit made before the event loop starts is only remembered, and a start
    // that then failed would still find the request.
    if (!m_shown) {
        GUILogPrintf("Shell: blockchain reset ignored: the main window has not been shown yet");
        return;
    }
    const QString reason = resetRefusal();
    if (!reason.isEmpty()) {
        refuseReset(reason);
        return;
    }
    m_reset_question_open = true;
    emit resetConfirmationRequested();
}

void ShellAdapter::answerBlockchainReset(bool yes)
{
    if (!m_reset_question_open) return;
    closeResetQuestion();
    if (!yes) return;
    // The question can stay open for hours, and an operation can start meanwhile.
    const QString reason = resetRefusal();
    if (!reason.isEmpty()) {
        refuseReset(reason);
        return;
    }
    // Nothing takes the request back. Made for a quit that is held, or before the
    // quit, it would let an ordinary quit much later delete the data.
    if (!userQuit()) {
        refuseReset(NoResetText());
        return;
    }
    GUILogPrintf("Shell: the user asked to delete the blockchain data; it is deleted when the wallet has shut down");
    m_request_reset();
}

void ShellAdapter::closeResetQuestion()
{
    if (!m_reset_question_open) return;
    m_reset_question_open = false;
    emit resetConfirmationClosed();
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

bool ShellAdapter::openLink(ShellAdapter::Link link)
{
    const QString address = LinkAddress(link);
    if (!address.isEmpty() && QDesktopServices::openUrl(QUrl(address))) return true;
    GUILogPrintf("Shell: page %d could not be opened: %s", static_cast<int>(link), address.toStdString());
    return false;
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

bool ShellAdapter::toggleWindow()
{
    return m_window_keeper && m_window_keeper->toggleWindow();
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
    closeResetQuestion();
}

void ShellAdapter::setQuitPending(bool pending)
{
    m_quit_pending = pending;
    if (!pending) return;
    closeExitQuestion();
    closeResetQuestion();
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

void ShellAdapter::setBlockchainReset(std::function<QString()> refusal, std::function<void()> request)
{
    m_reset_refusal = std::move(refusal);
    m_request_reset = std::move(request);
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
