// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_SHELLADAPTER_H
#define BITCOIN_QT_QUICK_SHELLADAPTER_H

#include <QtQml/qqmlregistration.h>

#include <QObject>
#include <QString>
#include <QSystemTrayIcon>
#include <QWindow>
#include <QtGlobal>

#include <qt/guiipcinfo.h>

#include <functional>
#include <type_traits>

class GuiFrontEnd;
class MainWindowKeeper;
class QQmlEngine;
class QJSEngine;

//! The QML singleton `Shell`: the application shell's state and requests. It is
//! owned by QmlProvider, which hands QML this instance through create(), so it
//! outlives every engine. Properties are read-only for QML; the C++-side
//! setters and notify functions are called by QmlFrontEnd and by the module's
//! other C++ classes.
class ShellAdapter : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(Shell)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(bool shown READ shown NOTIFY shownChanged)
    Q_PROPERTY(bool startMinimized READ startMinimized NOTIFY startMinimizedChanged)
    Q_PROPERTY(bool quitRequested READ quitRequested NOTIFY quitRequestedChanged)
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
    //! A page that openLink() opens in the browser.
    enum Link { BlockExplorer, Exchange, BoincStatistics, Chat, Website, Boinc, Wiki, Faq, Guides };
    Q_ENUM(Link)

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
    //! may close and the application quits, as always once quitRequested is set.
    //! False: with minimize-on-close and a tray the window was minimized, or
    //! hidden if minimize-to-tray is on or on macOS; or requestExit()
    //! returned false.
    Q_INVOKABLE bool requestClose();
    //! Exit in the menus, Ctrl+Q, and a close that neither minimizes nor hides.
    //! With confirm-on-close it emits exitConfirmationRequested(), again on each
    //! call while the question is open; not on macOS, while setQuitPending() is
    //! set, or once quitRequested is set. True when the quit was made, now or
    //! before; false when it waits for the answer or is held.
    Q_INVOKABLE bool requestExit();
    //! Closes the open question; yes also makes the user's quit. Ignored while
    //! no question is open.
    Q_INVOKABLE void answerExitConfirmation(bool yes);
    //! Asks whether to delete the blockchain data: emits
    //! resetConfirmationRequested(), again on each call while the question is
    //! open. Refused, with the reason in a coreMessage(), in a split build, once
    //! a quit was asked for, and for the reason setBlockchainReset() supplies;
    //! an open question is then closed. Only logged, and nothing asked, before
    //! the main window was first shown.
    Q_INVOKABLE void requestBlockchainReset();
    //! Ignored while no question is open. Yes is refused for the same reasons.
    //! Otherwise it makes the user's quit, without the exit question, and only
    //! when that quit was made, in this call, has the data deleted.
    Q_INVOKABLE void answerBlockchainReset(bool yes);
    //! Whether a minimized main window belongs in the tray: minimize-to-tray is
    //! on, there is a tray to bring it back from and quitRequested is false.
    //! Never on macOS.
    Q_INVOKABLE bool hidesWhenMinimized() const;
    //! Raises and activates the application's modal window, if one is open, and
    //! restores it first when it is minimized. Of several it is the one opened
    //! last, which blocks the others. A dialog open on top of that window, as
    //! Qt's own folder dialog, is raised after it and activated in its place: it
    //! is not modal itself, and the window under it takes no input. False when
    //! no modal window is open: the caller then activates its own window.
    Q_INVOKABLE bool raiseModalWindow();
    //! Opens a page in the browser. The addresses are here, and QML names a page
    //! only by its Link. False, with a line in the log, when no program took it.
    Q_INVOKABLE bool openLink(Link link);
    //! The MainWindowKeeper functions of these names.
    Q_INVOKABLE void prepareWindow(QWindow* window);
    Q_INVOKABLE void minimizeWindow();
    Q_INVOKABLE void restoreWindow();
    //! False without a keeper.
    Q_INVOKABLE bool toggleWindow();

    int marker() const { return m_marker; }
    bool shown() const { return m_shown; }
    bool startMinimized() const { return m_start_minimized; }
    bool quitRequested() const { return m_quit_requested; }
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

    //! setShown, setStartMinimized and setQuitRequested emit their NOTIFY
    //! signal only when the value changes; setIpcInfo always emits;
    //! setWindowOptions, setTrayAvailableProbe, setMacCloseRule, setUserQuit,
    //! setBlockchainReset and setWindowKeeper emit nothing.
    void setShown(bool shown);
    void setStartMinimized(bool minimized);
    //! Sets quitRequested to true and closes the open questions.
    void setQuitRequested();
    //! True: the program is going to end whatever the user answers, because a held
    //! quit waits, or closing an open notice ends it; the open questions are
    //! closed. False: exits are asked about again.
    void setQuitPending(bool pending);
    //! Stores the three window options.
    void setWindowOptions(bool minimize_to_tray, bool minimize_on_close, bool confirm_on_close);
    //! Replaces the live system-tray check (the default); an empty function
    //! restores the default.
    void setTrayAvailableProbe(std::function<bool()> probe);
    //! For tests: replaces the platform's own rule, macOS's or the others'.
    void setMacCloseRule(bool mac) { m_mac_close_rule = mac; }
    //! Sets what a quit the user asks for calls; it returns whether the quit was
    //! made, and false when it is held. With none set, the default, or an empty
    //! function, the front end's requestQuit() is called and the quit counts as
    //! made.
    void setUserQuit(std::function<bool()> user_quit);
    //! `refusal` returns why the blockchain data cannot be reset now, or an
    //! empty text; it is called when the question opens and again at Yes.
    //! `request` has the data deleted when the process ends, and cannot be taken
    //! back. Until both are set every reset is refused.
    void setBlockchainReset(std::function<QString()> refusal, std::function<void()> request);
    //! Closes an open reset question as No.
    void closeResetQuestion();
    //! `keeper` must outlive every engine.
    void setWindowKeeper(MainWindowKeeper* keeper);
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
    void ipcInfoChanged();
    void coreMessage(const QString& caption, const QString& message, bool modal);
    void updateAvailable(const QString& caption, const QString& version, int updateVersion, const QString& message);
    void buildMismatchWarning(const QString& guiCommit, const QString& nodeCommit);
    void showMainRequested(bool minimized);
    void hideMainRequested();
    void hideToTrayRequested();
    void minimizeRequested();
    void exitConfirmationRequested();
    void exitConfirmationClosed();
    void resetConfirmationRequested();
    void resetConfirmationClosed();

private:
    //! Asks for the user's quit; true when it was made.
    bool userQuit();
    void closeExitQuestion();
    //! Why there can be no reset now, or an empty text.
    QString resetRefusal() const;
    //! Closes the question, and logs and shows `reason`.
    void refuseReset(const QString& reason);

    GuiFrontEnd* m_frontend; //!< Never null: set from the constructor's reference.
    int m_marker;
    bool m_shown{false};
    bool m_start_minimized{false};
    bool m_quit_requested{false};
    bool m_quit_pending{false};
    bool m_exit_question_open{false};
    bool m_reset_question_open{false};
    bool m_minimize_to_tray{false};
    bool m_minimize_on_close{false};
    bool m_confirm_on_close{false};
#ifdef Q_OS_MACOS
    bool m_mac_close_rule{true};
#else
    bool m_mac_close_rule{false};
#endif
    //! Whether a system tray is available; see setTrayAvailableProbe().
    std::function<bool()> m_tray_available{&QSystemTrayIcon::isSystemTrayAvailable};
    std::function<bool()> m_user_quit; //!< See setUserQuit().
    std::function<QString()> m_reset_refusal; //!< See setBlockchainReset().
    std::function<void()> m_request_reset;    //!< See setBlockchainReset().
    MainWindowKeeper* m_window_keeper{nullptr};
    GuiIpcInfo m_ipc;
};

static_assert(!std::is_default_constructible_v<ShellAdapter>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_SHELLADAPTER_H
