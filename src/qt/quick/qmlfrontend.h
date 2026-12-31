// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_QMLFRONTEND_H
#define BITCOIN_QT_QUICK_QMLFRONTEND_H

#include <qt/guifrontend.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>

#include <QObject>
#include <QString>
#include <QUrl>

#include <exception>
#include <functional>
#include <memory>
#include <string>

class MainWindowKeeper;
class QQmlEngine;
class QWindow;
class ShellAdapter;

//! The target of bitcoin.cpp's string-invoked core bridges. Its slots only emit
//! signals and return, so the core thread is never held by QML.
class QmlCoreBridge : public QObject
{
    Q_OBJECT

public:
    explicit QmlCoreBridge(ShellAdapter& shell);

    //! The URI is kept until the send screen's adapter claims it.
    QString pendingUri() const;
    //! Returns the pending URI and clears it.
    QString takePendingUri();

public Q_SLOTS:
    //! A core message: emitted on Shell.coreMessage.
    void error(const QString& caption, const QString& message, bool modal);
    void update(const QString& caption, const QString& version, int update_version, const QString& message);
    //! Stores the URI as the pending one and signals it.
    void handleURI(const QString& uri);

Q_SIGNALS:
    void pendingUriChanged();

private:
    ShellAdapter& m_shell;
    QString m_pending_uri;
};

//! The QML front end: a GuiFrontEnd that loads a QML root given by URL and
//! delivers every core message queued, so no core thread waits for QML. It
//! owns its call runner and the provider of the module's singletons.
class QmlFrontEnd : public GuiFrontEnd
{
public:
    //! What the composition root wires in: how a call runner recognises and
    //! reports a lost daemon connection (IsDaemonDisconnectMessage,
    //! QuitOnDaemonConnectionLost), how it hands any other exception a call
    //! threw to the GUI thread (on_failure, HandleGuiThreadException), and how
    //! the user's blockchain reset is requested (RequestBlockchainReset).
    //! Injected, so this module does not link the composition root. Quit needs no
    //! callback: RequestGuiQuit and RequestGuiQuitForCoreStop call the
    //! registered front end, and the module's own quit paths call it directly.
    struct Callbacks
    {
        std::function<bool(const std::string&)> is_disconnect;
        std::function<void(const std::string&)> on_disconnect;
        //! GUI thread: any other exception a runner call threw
        //! (HandleGuiThreadException). It must not throw.
        std::function<void(std::exception_ptr)> on_failure;
        //! GUI thread: the blockchain data is to be deleted once this process
        //! has shut down (RequestBlockchainReset). Called only after the user's
        //! Yes, in the call that made the quit.
        std::function<void()> request_blockchain_reset;
    };

    //! Throws std::invalid_argument naming the empty member if any callback
    //! is empty.
    QmlFrontEnd(QUrl root_url, Callbacks callbacks);
    ~QmlFrontEnd() override;

    //! Creates the engine, loads the root and returns the core-message bridge.
    //! Call it once per front end: destroyMain() closes the call runner for
    //! good, so a second call throws std::logic_error, also after destroyMain().
    //! Throws GuiFrontEndUnusable when the root does not load.
    QObject* construct() override;
    //! Closes the call runner and moves it to a new generation, then destroys
    //! the bridge, the root, the engine and the window of nativeWindowId(), in
    //! that order; idempotent.
    void destroyMain() override;
    //! Marks the splash active and returns its adapter.
    QObject* createSplash() override;
    void finishSplash() override;
    void destroySplash() override;
    void showBuildMismatchWarning(const QString& gui_commit, const QString& node_commit) override;
    void setIpcConnectionInfo(const GuiIpcInfo& info) override;
    //! Stores the model pointers and attaches the provider's adapters; the
    //! settings adapter tells the shell the window options.
    void attachModels(const ModelBundle& models) override;
    //! Asks the root to show its main window and sets Shell.shown. A quit
    //! requested before the event loop runs is posted again here, so the event
    //! loop delivers it as soon as it starts.
    void showMain(bool minimized) override;
    //! The native id of a window that is never shown, created by construct()
    //! and destroyed by destroyMain(); 0 outside that span. On Windows,
    //! WinShutdownMonitor sees WM_QUERYENDSESSION only through a Qt window's
    //! procedure, and before showMain() the root has a window only while it
    //! shows its splash or a core message: StartGridcoinQt activates the splash
    //! only with -splash on and -min off, and finishSplash() closes it, so
    //! during the start-up wait the root may have none.
    WId nativeWindowId() override;
    //! Records the quit on the shell and quits the application. Quit does
    //! nothing outside the event loop; the flag makes the root's close handler
    //! accept closes once a quit was requested. Never held: a termination
    //! signal, a session end, and the end of a hold come here.
    void requestQuit() override;
    //! Holds the quit while SecurityAdapter has an ending of an encryption or a
    //! passphrase change that the user must still read, and then makes it once.
    //! After an encryption that threw, the runner's policy ends the process
    //! instead. While the quit is held, the client model's poll of the core and
    //! Network's timers are stopped. In the single-process build nothing holds
    //! it.
    void requestQuitForCoreStop() override;
    //! The quit the user asks for inside the application: the tray, the main
    //! window's close, Qt.quit(), "Quit Gridcoin" and a Yes to the blockchain
    //! reset. True when the quit was made; false when it is held, in both builds,
    //! because a passphrase change runs or an encryption's notice is about to
    //! open, and is made later. On macOS the Dock's Quit does not come here: Qt
    //! hands it to the application, as it does a logout. Cmd+Q and the
    //! application menu's Quit should come here through the menu bar's Exit
    //! entry, which has the role of that Quit; this is untried on macOS.
    bool requestUserQuit();
    bool queuesModalCoreMessages() const override;

    QmlCallRunner& callRunner();
    QmlProvider& provider();
    MainWindowKeeper& windowKeeper();
    QObject* rootObject() const;

protected:
    //! Stores the main window's position, size and state, tells QML to hide its
    //! windows, hides any top-level window still visible, then cancels the
    //! runner's queued calls and waits for its in-flight serial call; pooled
    //! calls are reaped by the composition root's global-pool waits.
    void hideMain() override;
    void detachClient() override;
    void detachWallet() override;
    void detachMRC() override;
    void detachResearcher() override;
    void detachVoting() override;
    void detachPSGT() override;
    //! Closes the call runner, so no call starts during the detach.
    void onDetachStarting() noexcept override;

private:
    static Callbacks ValidateCallbacks(Callbacks callbacks);
    //! The wallet operation in progress for which a blockchain reset is refused,
    //! as a text for the user, or an empty text. The quit would drop what the
    //! user is in the middle of.
    QString blockchainResetRefusal() const;
    ShellAdapter& shell();
    //! The program's icon, which its windows show: BitcoinGUI's for the network.
    //! Not on macOS, as there.
    void updateProgramIcon();

    QUrl m_root_url;
    Callbacks m_callbacks;
    std::unique_ptr<QmlProvider> m_provider;   // destroyed after the runner, the engine, the root and the bridge
    std::unique_ptr<MainWindowKeeper> m_window_keeper; // the provider's shell points to it
    std::unique_ptr<QmlCallRunner> m_runner;    // destroyed before the provider
    std::unique_ptr<QWindow> m_anchor;          // never shown; see nativeWindowId()
    std::unique_ptr<QQmlEngine> m_engine;
    std::unique_ptr<QObject> m_root;
    std::unique_ptr<QmlCoreBridge> m_bridge;
    bool m_constructed{false};                  // set by construct(), never cleared
    bool m_quit_remembered{false};              // a held quit waits for the end of its hold
    ClientModel* m_client{nullptr};
    WalletModel* m_wallet{nullptr};
    MRCModel* m_mrc{nullptr};
    ResearcherModel* m_researcher{nullptr};
    VotingModel* m_voting{nullptr};
    interfaces::PSGTPoolContext* m_psgt{nullptr};
};

#endif // BITCOIN_QT_QUICK_QMLFRONTEND_H
