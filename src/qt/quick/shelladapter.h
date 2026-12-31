// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_SHELLADAPTER_H
#define BITCOIN_QT_QUICK_SHELLADAPTER_H

#include <QtQml/qqmlregistration.h>

#include <QObject>
#include <QString>
#include <QSystemTrayIcon>

#include <qt/guiipcinfo.h>

#include <functional>
#include <type_traits>

class GuiFrontEnd;
class QQmlEngine;
class QJSEngine;

//! The QML singleton `Shell`: the application shell's state and requests. It is
//! owned by QmlProvider, which hands QML this instance through create(), so it
//! outlives every engine. Properties are read-only for QML; the C++-side
//! setters and notify functions are called by QmlFrontEnd.
class ShellAdapter : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(Shell)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(bool shown READ shown NOTIFY shownChanged)
    Q_PROPERTY(bool startMinimized READ startMinimized NOTIFY startMinimizedChanged)
    Q_PROPERTY(bool quitRequested READ quitRequested NOTIFY quitRequestedChanged)
    Q_PROPERTY(bool keepsStartupMessages READ keepsStartupMessages NOTIFY keepsStartupMessagesChanged)
    Q_PROPERTY(bool ipcActive READ ipcActive NOTIFY ipcInfoChanged)
    Q_PROPERTY(bool ipcGitCommitMismatch READ ipcGitCommitMismatch NOTIFY ipcInfoChanged)
    Q_PROPERTY(QString ipcGuiVersion READ ipcGuiVersion NOTIFY ipcInfoChanged)
    Q_PROPERTY(QString ipcNodeVersion READ ipcNodeVersion NOTIFY ipcInfoChanged)
    Q_PROPERTY(QString ipcNodeBuiltAt READ ipcNodeBuiltAt NOTIFY ipcInfoChanged)
    Q_PROPERTY(QString ipcSchema READ ipcSchema NOTIFY ipcInfoChanged)
    Q_PROPERTY(QString ipcProtocol READ ipcProtocol NOTIFY ipcInfoChanged)
    Q_PROPERTY(QString ipcSocketPath READ ipcSocketPath NOTIFY ipcInfoChanged)
    Q_PROPERTY(QString ipcNodeIdentity READ ipcNodeIdentity NOTIFY ipcInfoChanged)
    Q_PROPERTY(QString ipcNetwork READ ipcNetwork NOTIFY ipcInfoChanged)

public:
    //! Who made the quit that is recorded.
    enum class QuitBy {
        User, //!< The user. In the split build also a termination signal or the end of the session.
        Core, //!< The core, which could not start or was asked to stop.
    };

    //! `marker` identifies the provider that owns this instance (the identity
    //! tests compare it).
    ShellAdapter(GuiFrontEnd& frontend, int marker);

    //! The singleton factory: hands QML the installed provider's Shell with C++
    //! ownership. Halts the process when no provider is installed.
    static ShellAdapter* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! The user asks to quit, through the function of setUserQuit(). The quit
    //! can be held: it is then made when the hold ends.
    Q_INVOKABLE void requestQuit();
    //! QML calls it from the main window's close handler: true means the window
    //! may close and the application quits, false that it was hidden to the tray
    //! instead, or that the quit is held and is made later; a hidden window with
    //! no tray could not be restored, so there is no hide without a tray.
    Q_INVOKABLE bool requestClose();
    //! Raises and activates the application's modal window, if one is open, and
    //! restores it first when it is minimized. Of several it is the one opened
    //! last, which blocks the others. A dialog open on top of that window, as
    //! Qt's own folder dialog, is raised after it and activated in its place: it
    //! is not modal itself, and the window under it takes no input. False when
    //! no modal window is open: the caller then activates its own window.
    Q_INVOKABLE bool raiseModalWindow();

    int marker() const { return m_marker; }
    bool shown() const { return m_shown; }
    bool startMinimized() const { return m_start_minimized; }
    bool quitRequested() const { return m_quit_requested; }
    //! True while the only quit recorded is the core's and the main window was
    //! never shown: the core could not start or was asked to stop, and the
    //! messages that may say why stay.
    bool keepsStartupMessages() const { return m_keeps_startup_messages; }
    bool ipcActive() const { return m_ipc.active; }
    bool ipcGitCommitMismatch() const { return m_ipc.git_commit_mismatch; }
    QString ipcGuiVersion() const { return m_ipc.gui_version; }
    QString ipcNodeVersion() const { return m_ipc.node_version; }
    QString ipcNodeBuiltAt() const { return m_ipc.node_built_at; }
    QString ipcSchema() const { return m_ipc.ipc_schema; }
    QString ipcProtocol() const { return m_ipc.ipc_protocol; }
    QString ipcSocketPath() const { return m_ipc.socket_path; }
    QString ipcNodeIdentity() const { return m_ipc.node_identity; }
    QString ipcNetwork() const { return m_ipc.network; }
    //! C++ only: the whole of what setIpcInfo() stored, the core's file paths
    //! included. Default values before the first setIpcInfo().
    const GuiIpcInfo& ipcInfo() const { return m_ipc; }

    //! setShown, setStartMinimized and setQuitRequested emit a NOTIFY signal
    //! only when its value changes; setIpcInfo always emits;
    //! setMinimizeOnClose, setTrayAvailableProbe and setUserQuit emit nothing.
    void setShown(bool shown);
    void setStartMinimized(bool minimized);
    //! Sets quitRequested to true, and keepsStartupMessages by who asked: a quit
    //! of the user's ends it, also after the core's.
    void setQuitRequested(QuitBy by = QuitBy::User);
    //! Whether closing the main window hides it to the tray instead of quitting.
    //! Sets only that option; see setWindowOptions().
    void setMinimizeOnClose(bool minimize_on_close);
    //! Stores the three window options. Only minimize-on-close is read today,
    //! by requestClose(); the other two are kept for the window behaviour that
    //! reads them.
    void setWindowOptions(bool minimize_to_tray, bool minimize_on_close, bool confirm_on_close);
    //! Replaces the live system-tray check that requestClose() makes (the
    //! default); an empty function restores the default.
    void setTrayAvailableProbe(std::function<bool()> probe);
    //! Sets what a quit the user asks for calls; it returns whether the quit was
    //! made, and false when it is held. With none set, the default, or an empty
    //! function, the front end's requestQuit() is called and the quit counts as
    //! made.
    void setUserQuit(std::function<bool()> user_quit);
    //! Emits ipcInfoChanged() once.
    void setIpcInfo(const GuiIpcInfo& info);

    //! Each notify function emits the matching signal and returns.
    void notifyCoreMessage(const QString& caption, const QString& message, bool modal);
    void notifyUpdateAvailable(const QString& caption, const QString& version, int update_version, const QString& message);
    void notifyBuildMismatch(const QString& gui_commit, const QString& node_commit);
    void notifyShowMain(bool minimized);
    void notifyHideMain();

signals:
    void shownChanged();
    void startMinimizedChanged();
    void quitRequestedChanged();
    void keepsStartupMessagesChanged();
    void ipcInfoChanged();
    void coreMessage(const QString& caption, const QString& message, bool modal);
    void updateAvailable(const QString& caption, const QString& version, int updateVersion, const QString& message);
    void buildMismatchWarning(const QString& guiCommit, const QString& nodeCommit);
    void showMainRequested(bool minimized);
    void hideMainRequested();
    void hideToTrayRequested();

private:
    void setKeepsStartupMessages(bool keeps);
    //! Asks for the user's quit; true when it was made.
    bool userQuit();

    GuiFrontEnd* m_frontend; //!< Never null: set from the constructor's reference.
    int m_marker;
    bool m_shown{false};
    bool m_start_minimized{false};
    bool m_quit_requested{false};
    bool m_keeps_startup_messages{false};
    bool m_minimize_to_tray{false};
    bool m_minimize_on_close{false};
    bool m_confirm_on_close{false};
    //! Whether a system tray is available; see setTrayAvailableProbe().
    std::function<bool()> m_tray_available{&QSystemTrayIcon::isSystemTrayAvailable};
    std::function<bool()> m_user_quit; //!< See setUserQuit().
    GuiIpcInfo m_ipc;
};

static_assert(!std::is_default_constructible_v<ShellAdapter>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_SHELLADAPTER_H
