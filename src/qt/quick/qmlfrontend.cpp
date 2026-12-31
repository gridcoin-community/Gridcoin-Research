// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/qmlfrontend.h>

#include <qt/clientmodel.h>
#include <qt/guilog.h>
#include <qt/optionsmodel.h>
#include <qt/quick/aboutinfo.h>
#include <qt/quick/clientstatus.h>
#include <qt/quick/debuginfo.h>
#include <qt/quick/mainwindowkeeper.h>
#include <qt/quick/networkadapter.h>
#include <qt/quick/qmlengine.h>
#include <qt/quick/recenttransactions.h>
#include <qt/quick/researchersummary.h>
#include <qt/quick/securityadapter.h>
#include <qt/quick/sendadapter.h>
#include <qt/quick/settingsadapter.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/splashadapter.h>
#include <qt/quick/votingsummary.h>
#include <qt/quick/walletbackup.h>
#include <qt/quick/walletopgate.h>
#include <qt/quick/walletpromptlatch.h>
#include <qt/quick/walletsummary.h>

#include <QCoreApplication>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QPixmap>
#include <QQmlEngine>
#include <QString>
#include <QWindow>
#include <QtGlobal>

#include <stdexcept>
#include <utility>

QmlCoreBridge::QmlCoreBridge(ShellAdapter& shell)
    : QObject(nullptr), m_shell(shell)
{
}

QString QmlCoreBridge::pendingUri() const
{
    return m_pending_uri;
}

QString QmlCoreBridge::takePendingUri()
{
    QString uri;
    uri.swap(m_pending_uri);
    return uri;
}

void QmlCoreBridge::error(const QString& caption, const QString& message, bool modal)
{
    m_shell.notifyCoreMessage(caption, message, modal);
}

void QmlCoreBridge::update(const QString& caption, const QString& version, int update_version, const QString& message)
{
    m_shell.notifyUpdateAvailable(caption, version, update_version, message);
}

void QmlCoreBridge::handleURI(const QString& uri)
{
    m_pending_uri = uri;
    emit pendingUriChanged();
}

QmlFrontEnd::Callbacks QmlFrontEnd::ValidateCallbacks(Callbacks callbacks)
{
    if (!callbacks.is_disconnect) {
        throw std::invalid_argument("QmlFrontEnd: callbacks.is_disconnect is empty");
    }
    if (!callbacks.on_disconnect) {
        throw std::invalid_argument("QmlFrontEnd: callbacks.on_disconnect is empty");
    }
    if (!callbacks.on_failure) {
        throw std::invalid_argument("QmlFrontEnd: callbacks.on_failure is empty");
    }
    if (!callbacks.request_blockchain_reset) {
        throw std::invalid_argument("QmlFrontEnd: callbacks.request_blockchain_reset is empty");
    }
    return callbacks;
}

QmlFrontEnd::QmlFrontEnd(QUrl root_url, Callbacks callbacks)
    : m_root_url(std::move(root_url)),
      m_callbacks(ValidateCallbacks(std::move(callbacks))),
      m_provider(std::make_unique<QmlProvider>(*this)),
      m_window_keeper(std::make_unique<MainWindowKeeper>()),
      m_runner(std::make_unique<QmlCallRunner>(
          QmlCallRunner::DisconnectPolicy{m_callbacks.is_disconnect, m_callbacks.on_disconnect,
                                          m_callbacks.on_failure}))
{
    shell().setWindowKeeper(m_window_keeper.get());
    shell().setUserQuit([this] { return requestUserQuit(); });
    shell().setBlockchainReset([this] { return blockchainResetRefusal(); }, m_callbacks.request_blockchain_reset);
    m_provider->security().setHoldEnded([this](bool may_quit) {
        // The quit is forgotten either way, so it is made once at most.
        if (std::exchange(m_quit_remembered, false) && may_quit) requestQuit();
        if (!may_quit) shell().setQuitPending(false);
    });
    // The network is read after the models are attached.
    ClientStatus& status = m_provider->clientStatus();
    QObject::connect(&status, &ClientStatus::networkChanged, &status, [this] { updateProgramIcon(); });
}

QmlFrontEnd::~QmlFrontEnd()
{
    destroyMain();
}

ShellAdapter& QmlFrontEnd::shell()
{
    return m_provider->shell();
}

void QmlFrontEnd::updateProgramIcon()
{
#ifndef Q_OS_MACOS
    // Through a pixmap, as BitcoinGUI does.
    QGuiApplication::setWindowIcon(QIcon(QPixmap(m_provider->clientStatus().isTestNet()
                                                     ? QStringLiteral(":/images/gridcoin_testnet")
                                                     : QStringLiteral(":/images/gridcoin"))));
#endif
}

QObject* QmlFrontEnd::construct()
{
    if (m_constructed) {
        throw std::logic_error("QmlFrontEnd::construct() called twice");
    }
    m_constructed = true;
    updateProgramIcon();
    // First, so a native window exists whatever the root does; create() makes
    // it now, not on the first winId() call.
    m_anchor = std::make_unique<QWindow>();
    m_anchor->create();
    m_engine = std::make_unique<QQmlEngine>();
    // Quit goes through the front end, like every other quit path. Only the
    // user reaches these two, so a hold on the user's quit applies.
    QObject::connect(m_engine.get(), &QQmlEngine::quit, m_engine.get(), [this] { requestUserQuit(); });
    // Qt.exit(code) too; the code is dropped: StartGridcoinQt sets the process status.
    QObject::connect(m_engine.get(), &QQmlEngine::exit, m_engine.get(), [this](int) { requestUserQuit(); });
    // QGuiApplication::lastWindowClosed is deliberately not connected: Qt emits
    // it from the event loop whenever the last visible window closes, even with
    // quit-on-last-window-closed off, and a secondary window closed while the
    // main window is hidden must not quit.
    m_root = SetupQmlEngine(*m_engine, *m_provider, m_root_url);
    if (!m_root) {
        GUILogPrintf("QML: the root %s did not load", m_root_url.toString().toStdString());
        // Without a root the process would run with no window and no tray.
        // StartGridcoinQt reports this and ends the GUI with EXIT_FAILURE before
        // the core starts; under -multiprocess the daemon keeps running.
        throw GuiFrontEndUnusable("QML: the root " + m_root_url.toString().toStdString() +
                                  " did not load; the QML errors are on stderr and in the GUI log "
                                  "(debug.log, or debug_gui.log under -multiprocess)");
    }
    m_bridge = std::make_unique<QmlCoreBridge>(m_provider->shell());
    return m_bridge.get();
}

void QmlFrontEnd::destroyMain()
{
    // First: no call starts and no result is delivered once the root is gone,
    // also on the paths that never reach the detach (a shutdown before the core
    // is ready, an early throw).
    m_runner->close();
    m_runner->bumpGeneration();
    m_bridge.reset();
    m_root.reset();
    m_engine.reset();
    m_anchor.reset();
}

QObject* QmlFrontEnd::createSplash()
{
    m_provider->splash().setActive(true);
    return &m_provider->splash();
}

void QmlFrontEnd::finishSplash()
{
    m_provider->splash().setFinished(true);
}

void QmlFrontEnd::destroySplash()
{
    // The adapter itself lives in the provider.
    m_provider->splash().setActive(false);
}

void QmlFrontEnd::showBuildMismatchWarning(const QString& gui_commit, const QString& node_commit)
{
    shell().notifyBuildMismatch(gui_commit, node_commit);
}

void QmlFrontEnd::setIpcConnectionInfo(const GuiIpcInfo& info)
{
    shell().setIpcInfo(info);
}

void QmlFrontEnd::attachModels(const ModelBundle& models)
{
    m_client = &models.client;
    m_wallet = &models.wallet;
    m_mrc = &models.mrc;
    m_researcher = &models.researcher;
    m_voting = &models.voting;
    m_psgt = models.psgt;
    m_window_keeper->setSettingsReady(true);

    m_provider->clientStatus().attach(models.client, *m_runner);
    m_provider->walletSummary().attach(models.wallet, models.client.getOptionsModel(), *m_runner);
    m_provider->researcherSummary().attach(models.researcher, models.client.getOptionsModel());
    m_provider->recentTransactions().attach(models.wallet, models.client.getOptionsModel(), *m_runner);
    m_provider->votingSummary().attach(models.voting, models.voting_manager, *m_runner);
    m_provider->aboutInfo().attach(models.client, *m_runner);
    m_provider->walletOps().attach(models.wallet_interface, *m_runner);
    m_provider->sendAdapter().attach(models.wallet, &models.client, *m_runner);
    m_provider->security().attach(models.wallet_interface, *m_runner, m_provider->walletPromptLatch(),
                                  m_callbacks.is_disconnect);
    // Flatpak puts that file into every sandbox it makes.
    m_provider->walletBackup().attach(models.client.node(), models.wallet_interface, *m_runner,
                                      m_provider->walletPromptLatch(), m_callbacks.is_disconnect,
                                      /*folder_only=*/QFileInfo::exists(QStringLiteral("/.flatpak-info")));
    // Only construct() creates the core bridge; a front end that never
    // constructed has no URI to hand over.
    if (m_bridge) {
        QmlCoreBridge* bridge = m_bridge.get();
        m_provider->sendAdapter().setUriSource([bridge] { return bridge->takePendingUri(); },
                                               [bridge](const QString& uri) { bridge->handleURI(uri); });
        QObject::connect(bridge, &QmlCoreBridge::pendingUriChanged,
                         &m_provider->sendAdapter(), &SendAdapter::claimPendingUri);
        m_provider->sendAdapter().claimPendingUri();
    }
    m_provider->settings().attach(models.client, models.client.getOptionsModel(), *m_runner);
    m_provider->network().attach(models.client, *m_runner);
    m_provider->debugInfo().attach(models.client, *m_runner);
}

void QmlFrontEnd::showMain(bool minimized)
{
    shell().setStartMinimized(minimized);
    shell().notifyShowMain(minimized);
    shell().setShown(true);
    // A quit requested before the event loop runs (a queued quit request handled
    // in StartGridcoinQt's readiness wait) did nothing then: quit acts only inside
    // the event loop. Post it again. Nothing processes events between this call
    // and the start of the event loop, so the loop delivers it once it starts.
    if (shell().quitRequested()) {
        QMetaObject::invokeMethod(qApp, &QCoreApplication::quit, Qt::QueuedConnection);
    }
}

WId QmlFrontEnd::nativeWindowId()
{
    return m_anchor ? m_anchor->winId() : 0;
}

void QmlFrontEnd::requestQuit()
{
    // Quit does nothing outside the event loop; the flag makes the root's close
    // handler accept closes once a quit was requested.
    shell().setQuitRequested();
    QCoreApplication::quit();
}

void QmlFrontEnd::requestQuitForCoreStop()
{
    // Remembered before the question: it can open a notice, and the hold of one
    // that could not be shown ends before the answer returns.
    m_quit_remembered = true;
    if (!m_provider->security().holdCoreStop()) {
        m_quit_remembered = false;
        requestQuit();
        return;
    }
    shell().setQuitPending(true);
    // The core has gone while the event loop still runs.
    if (m_client) m_client->stopPolling();
    m_provider->network().stopPolling();
}

bool QmlFrontEnd::requestUserQuit()
{
    if (!m_provider->security().holdUserQuit()) {
        requestQuit();
        return true;
    }
    m_quit_remembered = true;
    shell().setQuitPending(true);
    return false;
}

QString QmlFrontEnd::blockchainResetRefusal() const
{
    // The latch covers the unlock another page asks for, as a send does, and
    // Security's prompts and calls. A backup does not hold it at its form or
    // while it copies.
    if (m_provider->security().busy() || m_provider->walletPromptLatch().busy() || m_provider->walletBackup().busy()) {
        return QCoreApplication::translate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished.");
    }
    return QString();
}

bool QmlFrontEnd::queuesModalCoreMessages() const
{
    return true;
}

QmlCallRunner& QmlFrontEnd::callRunner()
{
    return *m_runner;
}

QmlProvider& QmlFrontEnd::provider()
{
    return *m_provider;
}

MainWindowKeeper& QmlFrontEnd::windowKeeper()
{
    return *m_window_keeper;
}

QObject* QmlFrontEnd::rootObject() const
{
    return m_root.get();
}

void QmlFrontEnd::hideMain()
{
    m_window_keeper->save();
    // Qt's own quit event, as a logout sends it, ends the event loop without
    // requestQuit(): the reset question is then still open, and gets no answer.
    shell().closeResetQuestion();
    // Hide first: the drain can wait for a long serial call, and no event loop
    // runs here. Drain cancels queued calls on both lanes and waits only for the
    // in-flight serial call; pooled calls are reaped by the composition root's
    // global-pool waits.
    shell().notifyHideMain();
    // A window a view opened with createObject(window) is out of the root's
    // reach, and Qt hides no transient child with its parent.
    for (QWindow* w : QGuiApplication::topLevelWindows()) {
        if (w->isVisible()) w->hide();
    }
    m_runner->drain();
}

void QmlFrontEnd::detachClient()
{
    m_client = nullptr;
    m_window_keeper->setSettingsReady(false);
    shell().setWindowOptions(false, false, false);
    m_provider->settings().detach();
    m_provider->clientStatus().detach();
    m_provider->aboutInfo().detach();
    m_provider->network().detach();
    m_provider->debugInfo().detach();
}

void QmlFrontEnd::detachWallet()
{
    m_wallet = nullptr;
    m_provider->walletSummary().detach();
    m_provider->recentTransactions().detach();
    // After the drain, so that no serial call uses the wallet. The gate and the
    // security adapter each cancel a passphrase check, or a change, still
    // running, and do not wait for it; nor is a backup's copy waited for.
    m_provider->walletOps().detach();
    m_provider->sendAdapter().detach();
    m_provider->security().detach();
    m_provider->walletBackup().detach();
}

void QmlFrontEnd::detachMRC()
{
    m_mrc = nullptr;
}

void QmlFrontEnd::detachResearcher()
{
    m_researcher = nullptr;
    m_provider->researcherSummary().detach();
}

void QmlFrontEnd::detachVoting()
{
    m_voting = nullptr;
    m_provider->votingSummary().detach();
}

void QmlFrontEnd::detachPSGT()
{
    m_psgt = nullptr;
}

void QmlFrontEnd::onDetachStarting() noexcept
{
    m_runner->close();
}
