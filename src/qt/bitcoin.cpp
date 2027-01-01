/*
 * W.J. van der Laan 2011-2012
 */


#include <QApplication>
#include "qt/guilog.h"
#include "util/syserror.h"
#include <QTimer>

#include "bitcoingui.h"
#include "guiipcinfo.h"
#include <qt/guifrontend.h>
#include "chainparams.h"
#include "chainparamsbase.h"
#include "clientmodel.h"
#include "walletmodel.h"
#include "researcher/researchermodel.h"
#include "mrcmodel.h"
#include "voting/votingmodel.h"
#include "optionsmodel.h"
#include "guiutil.h"
#include "qt/guiipcworker.h"
#include "qt/intro.h"
#include "guiconstants.h"
#include "interfaces/init.h"
#include "interfaces/mrc.h"
#include "interfaces/node.h"
#include "interfaces/psgt.h"
#include "interfaces/researcher.h"
#include "interfaces/sidestake.h"
#include "interfaces/gui_state.h"
#include "interfaces/handler.h"
#include "interfaces/voting.h"
#include "interfaces/wallet.h"
#include "interfaces/wallet_coin_source.h"
#include "interfaces/wallet_tx_source.h"
#include "init.h"
#include "node/shutdown.h"
#ifdef ENABLE_MULTIPROCESS
#include "ipc/connect.h"
#include "ipc/handshake.h"
#include "ipc/process.h"
#include "qt/coreconnectwait.h"
#ifdef WIN32
#include "ipc/win_attest.h"
#include "util/win_acl.h"
#endif
#endif
#include "node/ui_interface.h"
#include "qtipcserver.h"
#include "guieventloop.h"
#include "sync.h"
#include "txdb.h"
#include "util.h"
#include "util/dir_permissions.h"
#include "util/proc_hardening.h"
#include "util/tls_libraries.h"
#include "util/strencodings.h"
#include "util/threadnames.h"
#ifdef WIN32
#include "util/win_admin_drop.h"
#endif
#include "winshutdownmonitor.h"
#include "gridcoin/upgrade.h"
#include "gridcoin/gridcoin.h"
#include "policy/fees.h"
#include "upgradeqt.h"
#include "validation.h"
#include "decoration.h"

#include <atomic>
#include <optional>
// Not inside the WIN32 guard below: GuiMain() sets the pool's expiry on every
// platform, so this file includes it directly. The teardown's wait for the
// pool's tasks is WaitForGlobalPoolTasks() in guieventloop.h.
#include <QThreadPool>
#ifndef WIN32
#include <QSocketNotifier>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#endif
#include <chrono>
#include <stdexcept>
#include <thread>

#include <QMessageBox>
#include <QCryptographicHash>
#include <QPushButton>
#include <QSettings>
#include <QGridLayout>
#include <QDebug>
#include <QLocale>
#include <QTranslator>
#include "qt/splashscreen.h"
#include <QLibraryInfo>
#include <QProcess>

// This eliminates the linter false positive on double include of QtPlugin
#if (defined(BITCOIN_NEED_QT_PLUGINS) && !defined(_BITCOIN_QT_PLUGINS_INCLUDED)) || defined(QT_STATICPLUGIN)
#include <QtPlugin>
#endif

#if defined(BITCOIN_NEED_QT_PLUGINS) && !defined(_BITCOIN_QT_PLUGINS_INCLUDED)
#define _BITCOIN_QT_PLUGINS_INCLUDED
#define __INSURE__
Q_IMPORT_PLUGIN(qcncodecs)
Q_IMPORT_PLUGIN(qjpcodecs)
Q_IMPORT_PLUGIN(qtwcodecs)
Q_IMPORT_PLUGIN(qkrcodecs)
Q_IMPORT_PLUGIN(qtaccessiblewidgets)
#endif

#if defined(QT_STATICPLUGIN)
#if defined(QT_QPA_PLATFORM_XCB)
Q_IMPORT_PLUGIN(QXcbIntegrationPlugin);
#elif defined(QT_QPA_PLATFORM_WINDOWS)
Q_IMPORT_PLUGIN(QWindowsIntegrationPlugin);
#elif defined(QT_QPA_PLATFORM_COCOA)
Q_IMPORT_PLUGIN(QCocoaIntegrationPlugin);
#endif
Q_IMPORT_PLUGIN(QSvgPlugin);
Q_IMPORT_PLUGIN(QSvgIconPlugin);
#endif

extern bool fQtActive;

// Need a global reference for the notifications to find the GUI
static QObject* guiref;
static QObject* splashref;
//! The live front end, registered by GuiMain() for its whole run.
static GuiFrontEnd* g_frontend = nullptr;

static void RegisterMetaTypes()
{
    // Register meta types used for QMetaObject::invokeMethod and Qt::QueuedConnection
    // (...Gridcoin has none yet...)

    // Register typedefs (see https://doc.qt.io/qt-5/qmetatype.html#qRegisterMetaType)
    qRegisterMetaType<int64_t>("int64_t");
    qRegisterMetaType<uint32_t>("uint32_t");
}

int StartGridcoinQt(int argc, char *argv[], QApplication& app, OptionsModel& optionsModel,
                    interfaces::Node& gui_node, interfaces::Init* interface_init,
                    const GuiIpcInfo& ipc_info, GuiFrontEnd& frontend, bool& core_started,
                    bool& startup_messages_read);

//! Early, deliberately LIMITED local settings read — run in GuiMain() BEFORE the
//! Qt translator is installed and BEFORE the Intro data-directory dialog.
//!
//! Exactly two GUI-client-scoped preferences must be in gArgs this early:
//!   -lang    : the Qt translator (installed right after) reads it; it is a
//!              GUI-only setting the core never reads.
//!   -datadir : the Intro dialog's default and GetDataDir() resolution need it.
//!
//! Both are read straight from the GUI's own QSettings (Gridcoin-Qt.conf) — no
//! node, no IPC, no core. This is intentionally NOT the full OptionsModel: in the
//! multiprocess build OptionsModel is constructed LATER, after the node connection,
//! because its core-state references (m_node / m_sidestake_manager) are bound to
//! the *remote* Init — which cannot exist yet here, since the datadir it connects
//! on is only chosen by the Intro dialog that this read precedes. So we read only
//! these two GUI-local args now and defer everything else (all core-state settings
//! included) to that later OptionsModel. Its QSettings-backed GUI-local prefs are
//! unaffected by where it is constructed.
static void EarlyReadGuiLangAndDatadir()
{
    QSettings settings;

    // -lang: GUI-local; SoftSet so an explicit command-line / conf -lang still wins.
    const QString language = settings.value("language", "").toString();
    if (!language.isEmpty()) {
        gArgs.SoftSetArg("-lang", language.toStdString());
    }

    // -datadir: a non-default datadir configured in the GUI becomes the default for
    // the Intro dialog / GetDataDir(). gArgs holds UTF-8, which is what
    // fs::path::string() returns on every platform: SetupEnvironment() makes it
    // UTF-8 on Windows.
    const QString configured_datadir = settings.value("dataDir").toString();
    if (!configured_datadir.isEmpty()
            && configured_datadir != GUIUtil::getDefaultDataDirectory()) {
        gArgs.SoftSetArg("-datadir", GUIUtil::qstringToBoostPath(configured_datadir).string());
    }
}

static void SetupUIArgs(ArgsManager& argsman)
{
    argsman.AddArg("-choosedatadir", strprintf("Choose data directory on startup (default: %u)", DEFAULT_CHOOSE_DATADIR),
                   ArgsManager::ALLOW_ANY, OptionsCategory::GUI);
    argsman.AddArg("-lang=<lang>", "Set language, for example \"de_DE\" (default: system locale)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::GUI);
    argsman.AddArg("-min", "Start minimized", ArgsManager::ALLOW_ANY, OptionsCategory::GUI);

    //TODO: Implement -resetguisettings. For right now this just does the same as -choosedatadir.
    argsman.AddArg("-resetguisettings", "Reset all settings changed in the GUI",
                   ArgsManager::ALLOW_ANY, OptionsCategory::GUI);
    argsman.AddArg("-splash", "Show splash screen on startup (default: 1)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::GUI);
    argsman.AddArg("-style", "Specify GUI style for Qt to use on Windows and MacOS (default: fusion)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::GUI);
    argsman.AddArg("-suppressnetworkgraph", "Suppress network graph (default: 0)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::GUI);
    argsman.AddArg("-devsyntheticcoins=<n>[:<groups>]",
                   "DEV ONLY: substitute a synthetic coin-control source with <n> coins over "
                   "<groups> address groups (<groups> is clamped to <n>; default groups: 3) "
                   "for windowed-model testing",
                   ArgsManager::ALLOW_ANY, OptionsCategory::GUI);
    argsman.AddArg("-autotrustidentity",
                   "In -multiprocess mode, silently re-bind when the daemon's wallet identity changes "
                   "for this data directory instead of prompting -- for instances where the wallet is "
                   "swapped deliberately, and for headless/scripted starts (default: 0)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::GUI);
    argsman.AddArg("-nobuildwarn",
                   "In -multiprocess mode, suppress the warning logged when the GUI and daemon were "
                   "built from different commits (default: 0)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::GUI);
    argsman.AddArg("-guilogfile=<file>",
                   "In -multiprocess mode the GUI runs as a separate process from the node and MUST NOT "
                   "share the node's debug log file (the node rotates it by rename, which would orphan the "
                   "GUI's writes). The GUI logs to its own file: this option names it (relative paths are "
                   "under the data directory). Default: the -debuglogfile name with \"_gui\" inserted "
                   "(e.g. debug_gui.log). Must resolve to a different path than -debuglogfile. Ignored "
                   "outside -multiprocess.",
                   ArgsManager::ALLOW_ANY, OptionsCategory::GUI);
    argsman.AddArg("-ipcserviceuser=<user>",
                   "Accept a core running as this account when connecting to -ipcdir (the system service). "
                   "Unset: only your own account.",
                   ArgsManager::ALLOW_ANY, OptionsCategory::GUI);
}

#ifdef ENABLE_MULTIPROCESS
//! Derive the default GUI log path from the node's log path by inserting "_gui"
//! before the extension (e.g. /data/debug.log -> /data/debug_gui.log), so the two
//! processes default to distinct files in the shared data directory.
static fs::path DeriveGuiLogPath(const fs::path& node_log)
{
    const std::string stem = node_log.stem().string();
    const std::string ext = node_log.extension().string();
    return node_log.parent_path() / fs::path(stem + "_gui" + ext);
}
#endif

static void ThreadSafeMessageBox(const std::string& message, const std::string& caption, int style)
{
    // Message from network thread
    if(guiref)
    {
        bool modal = (style & CClientUIInterface::MODAL);
        // The front end decides whether a modal message may hold this thread
        // until the user answers; see DeliverCoreMessage.
        DeliverCoreMessage(guiref, g_frontend, caption, message, modal);
    }
    else
    {
        GUILogPrintf("%s: %s", caption, message);
        tfm::format(std::cerr, "%s: %s\n", caption.c_str(), message.c_str());
    }
}

static void ThreadSafeHandleURI(const std::string& strURI)
{
    if(!guiref)
        return;

    QMetaObject::invokeMethod(guiref, "handleURI", GUIUtil::blockingGUIThreadConnection(),
                               Q_ARG(QString, QString::fromStdString(strURI)));
}

static void InitMessage(const std::string &message)
{
    if(splashref)
    {
        QMetaObject::invokeMethod(splashref, "showMessage",
                                  Qt::QueuedConnection,
                                  Q_ARG(QString, QString::fromStdString(message)),
                                  Q_ARG(int, Qt::AlignBottom|Qt::AlignHCenter));
    }
}

static void UpdateMessageBox(const std::string& version, const int& update_version, const std::string& message)
{
    std::string caption = _("Gridcoin Update Available");

    if (guiref)
    {
        QMetaObject::invokeMethod(guiref, "update", Qt::QueuedConnection,
                                   Q_ARG(QString, QString::fromStdString(caption)),
                                   Q_ARG(QString, QString::fromStdString(version)),
                                   Q_ARG(int, update_version),
                                   Q_ARG(QString, QString::fromStdString(message)));
    }

    else
    {
        GUILogPrintf("\r\n%s:\r\n%s", caption, message);
        tfm::format(std::cerr, "\r\n%s:\r\n%s\r\n", caption.c_str(), message.c_str());
    }
}

void RequestGuiQuit()
{
    if (g_frontend) {
        g_frontend->requestQuit();
    } else {
        // Only for a post that arrives before GuiMain() registers the front end.
        BitcoinGUI::requestQuit();
    }
}

void RequestGuiQuitForCoreStop()
{
    if (g_frontend) {
        g_frontend->requestQuitForCoreStop();
    } else {
        // Only for a post that arrives before GuiMain() registers the front end.
        BitcoinGUI::requestQuitForCoreStop();
    }
}

static void QueueShutdown()
{
    // Route a core-initiated shutdown through RequestGuiQuitForCoreStop() and the
    // front end's requestQuitForCoreStop() so the explicit-shutdown flag is set
    // and minimize-on-close doesn't veto the quit
    // on Qt6 (see BitcoinGUI::closeEvent / issue #2995). This fires for the
    // shutdown of the node in this process: in the monolith, the core's stop,
    // posted as requestQuitForCoreStop (no message holds the monolith's quit).
    // The split GUI's local node is never shut down: its session end quits
    // through requestQuitForSessionEnd, and the core's stop arrives as the
    // dropped connection. The functor overload is compile-time checked, unlike a
    // string-named invokeMethod.
    QMetaObject::invokeMethod(QCoreApplication::instance(),
                              [] { RequestGuiQuitForCoreStop(); },
                              Qt::QueuedConnection);
}

/*
   Translate string to current locale using Qt.
 */
static std::string Translate(const char* psz)
{
    return QCoreApplication::translate("bitcoin-core", psz).toStdString();
}

/* qDebug() message handler --> debug.log */
static void DebugMessageHandler(QtMsgType type, const QMessageLogContext& context, const QString &msg)
{
    Q_UNUSED(context);
    if (type == QtDebugMsg) {
        GUILogPrint(GUILogCategory::QT, "GUI: %s", msg.toStdString());
    } else {
        GUILogPrintf("GUI: %s", msg.toStdString());
    }
}

//! Defined below (it needs the log-archive thread handle). Declared here because
//! handleRunawayException's exit(1) runs static destructors, and destroying a
//! still-joinable std::thread calls std::terminate.
static void JoinGuiArchiveThread();

/* Handle runaway exceptions. Shows a message box with the problem and quits the program.
 */
static void handleRunawayException(std::exception *e)
{
    PrintExceptionContinue(e, "Runaway exception");
    QMessageBox::critical(nullptr, "Runaway exception", BitcoinGUI::tr("A fatal error occurred. Gridcoin can no longer continue safely and will quit.") + QString("\n") + QString::fromStdString(strMiscWarning));
    // exit() runs static destructors, so the log-archive thread must be reaped
    // first: ~std::thread on a joinable thread is std::terminate, which would turn
    // this reported-and-explained fatal error into a bare SIGABRT.
    JoinGuiArchiveThread();
    exit(1);
}

//! Latch so the graceful-quit path (and its log line) fires only once even if
//! many proxy calls fail in quick succession while the connection tears down.
static std::atomic<bool> g_daemon_connection_lost{false};

//! True when an exception's text is libmultiprocess's "this connection is gone"
//! raise (what Gridcoin's IpcLogFn turns into a std::runtime_error). Defined once
//! so every place that has to distinguish "the daemon went away" from "a real
//! bug" -- GridcoinApplication::notify(), the QML call runner's disconnect policy
//! (MakeQmlFrontEnd) and HandleGuiThreadException (through RouteGuiException),
//! and the try/catch around the whole GUI lifetime in StartGridcoinQt() -- tests
//! the same substrings and cannot drift.
bool IsDaemonDisconnectMessage(const std::string& msg)
{
    return msg.find("interrupted by disconnect") != std::string::npos
        || msg.find("called after disconnect") != std::string::npos;
}

//! Post a graceful, popup-free GUI quit to the Qt main thread when the node
//! connection is lost -- the same path a core-initiated shutdown takes
//! (QueueShutdown / requestQuitForCoreStop). Deliberately NO modal dialog: a modal would
//! hang an unattended or remote GUI. Safe if the QCoreApplication is already gone.
void QuitOnDaemonConnectionLost(const char* reason)
{
    // The LOG line is one-shot -- a tearing-down connection fails many proxy calls
    // in quick succession and one line is enough -- but the POST is not. The
    // queued requestQuit is the only thing that ends the event loop, so making it
    // one-shot would make the very first post a single point of failure: posted
    // before exec() starts, or while a nested event loop (a modal, a progress
    // dialog) owns the stack, it can be consumed without ending the outer loop and
    // nothing would ever retry it. Re-posting on every call is idempotent
    // (requestQuit is), and costs nothing once the loop is actually gone.
    if (!g_daemon_connection_lost.exchange(true)) {
        GUILogPrintf("IPC: %s; closing the GUI", reason);
    }
    if (QCoreApplication* qapp = QCoreApplication::instance()) {
        QMetaObject::invokeMethod(qapp, [] { RequestGuiQuitForCoreStop(); }, Qt::QueuedConnection);
    }
}

#ifdef ENABLE_MULTIPROCESS
//! QSettings key under which the GUI remembers the node identity token it bound to
//! for this data directory. Keyed by a hash of the canonical datadir so no path is
//! stored; the datadir is the rendezvous point the GUI and node already share.
static QString NodeIdentitySettingsKey()
{
    fs::path dir;
    try {
        dir = fs::canonical(GetDataDir());
    } catch (const std::exception&) {
        dir = GetDataDir(); // canonical() can throw (permissions); a stable raw path still works
    }
    const std::string s = dir.string();
    const QByteArray h = QCryptographicHash::hash(QByteArray(s.data(), static_cast<int>(s.size())),
                                                  QCryptographicHash::Sha256)
                             .toHex();
    return QStringLiteral("ipc/identity/") + QString::fromLatin1(h);
}

//! GUI-side identity binding + soft-warnings after a successful handshake
//! (Phase-2 design section 4.2/4.3). The wire compatibility (schema/protocol/
//! network) was already verified in ClientHandshake; here we confirm the node is
//! serving the same wallet the GUI bound to for this datadir, and surface any
//! mixed-build warning. Returns false only when the GUI must exit (a wallet change
//! the user declined). -autotrustidentity turns the prompt into a silent rebind
//! for instances that swap wallets deliberately (and for headless/scripted starts).
static bool ResolveNodeIdentity(const ipc::HandshakeResult& hs)
{
    QSettings settings;
    const QString key = NodeIdentitySettingsKey();
    const QString reported = QString::fromStdString(hs.remote_ident.identity_token);
    const QString stored = settings.value(key).toString();

    const auto persist = [&](const QString& token) {
        // Never persist an empty token: that would erase the binding and silently
        // disable the wallet-swap guard. (Only Mismatch/FirstSeen persist, and both
        // have a non-empty reported token; this is a defensive backstop.)
        if (token.isEmpty()) return;
        settings.setValue(key, token);
        settings.sync();
        if (settings.status() != QSettings::NoError) {
            GUILogPrintf("WARN: IPC: could not persist the node-identity binding "
                         "(QSettings status %d); the wallet-swap guard is disabled this session",
                         static_cast<int>(settings.status()));
        }
    };

    const bool autotrust = gArgs.GetBoolArg("-autotrustidentity", false);

    switch (ipc::CheckIdentityBinding(reported.toStdString(), stored.toStdString())) {
    case ipc::BindOutcome::Match:
        break;
    case ipc::BindOutcome::UnavailableFresh:
        GUILogPrintf("WARN: IPC: the daemon reported no wallet identity (binding unavailable); "
                     "proceeding without the wallet-swap guard");
        break;
    case ipc::BindOutcome::FirstSeen:
        GUILogPrint(GUILogCategory::IPC,
                    "IPC: bound to the daemon's wallet identity for this data directory");
        persist(reported);
        break;
    case ipc::BindOutcome::Mismatch: {
        // A different (non-empty) wallet identity than the one bound here.
        if (autotrust) {
            GUILogPrintf("WARN: IPC: the daemon's wallet identity changed; -autotrustidentity set -> "
                         "re-binding to the new wallet without prompting");
            persist(reported);
            break;
        }
        QMessageBox box(QMessageBox::Warning, PACKAGE_NAME,
                        QObject::tr("The wallet in this data directory appears to have changed since "
                                    "you last connected to the Gridcoin daemon from here (it may have "
                                    "been replaced or restored).\n\nTrust this wallet and remember it, "
                                    "or quit?"));
        QPushButton* trust = box.addButton(QObject::tr("Trust this wallet"), QMessageBox::AcceptRole);
        QPushButton* quit = box.addButton(QObject::tr("Quit"), QMessageBox::RejectRole);
        box.setDefaultButton(quit);
        box.exec();
        if (box.clickedButton() == trust) {
            GUILogPrintf("IPC: user trusted the changed wallet identity -> re-binding");
            persist(reported);
            break;
        }
        GUILogPrintf("IPC: user declined the changed wallet identity -> quitting "
                     "(relaunch with -autotrustidentity to accept it non-interactively)");
        return false;
    }
    case ipc::BindOutcome::UnavailableStored: {
        // The daemon reports NO wallet identity though a binding exists here (a
        // downgrade signal -- e.g. the node's UUID could not be minted). Never
        // erase the existing binding by persisting empty; keep it armed so a later
        // real token is still checked.
        //
        // -autotrustidentity suppresses the prompt here too. It has to: the flag's
        // whole purpose is unattended starts, and refusing to start when nobody can
        // click a button would be a worse failure than the one it is guarding
        // against. Refusing here would also be incoherent -- the same flag already
        // accepts a *changed* wallet silently in the Mismatch arm above, which is
        // the strictly stronger concession.
        //
        // What the flag does NOT do here is rebind: Mismatch persists the new token,
        // this arm deliberately persists nothing. The binding survives the session,
        // so the guard re-arms the moment the node reports a real token again. Only
        // this session's verification is given up, and the WARN says so.
        if (autotrust) {
            GUILogPrintf("WARN: IPC: the daemon reports no wallet identity though a binding exists; "
                         "-autotrustidentity set -> proceeding, keeping the existing binding");
            break;
        }
        QMessageBox box(QMessageBox::Warning, PACKAGE_NAME,
                        QObject::tr("The Gridcoin daemon is no longer reporting a wallet identity, "
                                    "though this front end was bound to one for this data directory. "
                                    "Proceed this time (the existing binding is kept), or quit?"));
        QPushButton* proceed = box.addButton(QObject::tr("Proceed"), QMessageBox::AcceptRole);
        QPushButton* quit = box.addButton(QObject::tr("Quit"), QMessageBox::RejectRole);
        box.setDefaultButton(quit);
        box.exec();
        if (box.clickedButton() == proceed) {
            GUILogPrintf("IPC: user proceeded past the missing wallet identity -> keeping the binding");
            break;
        }
        GUILogPrintf("IPC: user declined the missing wallet identity -> quitting");
        return false;
    }
    }

    // Soft (non-fatal) findings.
    for (const ipc::SoftWarn w : hs.soft) {
        if (w == ipc::SoftWarn::GuiOlderMinor) {
            GUILogPrint(GUILogCategory::IPC,
                        "IPC: the daemon speaks a newer IPC schema minor than this GUI "
                        "(forward-compatible; some newer features may be unavailable)");
        } else if (w == ipc::SoftWarn::GitCommitMismatch && !gArgs.GetBoolArg("-nobuildwarn", false)) {
            GUILogPrintf("WARN: IPC: the GUI (%s) and daemon (%s) were built from different "
                         "commits; mixed builds can behave unexpectedly",
                         ipc::GetLocalBuildInfo().git_commit, hs.remote_build.git_commit);
        }
    }
    return true;
}

//! What one connect attempt produced.
struct CoreConnectAttempt
{
    std::optional<ipc::GuiConnection> connection;
    ipc::ConnectFailure failure;
};

//! One connect attempt to the core in \p ipc_dir. If the core later drops the
//! connection, the GUI quits.
static CoreConnectAttempt AttemptCoreConnect(const fs::path& ipc_dir)
{
    CoreConnectAttempt attempt;
    attempt.connection = ipc::ConnectToNode(ipc_dir, attempt.failure, /*on_disconnect=*/[] {
        QuitOnDaemonConnectionLost("lost connection to the Gridcoin daemon");
    });
    return attempt;
}

//! Connect to the core in \p ipc_dir, waiting for one that is still starting.
//!
//! Every attempt runs on the modal GuiIpcWorker while WaitForCore keeps the GUI
//! thread's event loop running (qt/coreconnectwait.h). ConnectRetry decides
//! which failures are retried (no cookie yet, or nothing listening, for up to
//! IPC_CONNECT_WAIT_MAX; a cookie that is denied, for IPC_COOKIE_DENIED_WAIT from
//! its first denial), every IPC_CONNECT_RETRY_INTERVAL. On failure,
//! including a canceled wait, \p failure says why.
static std::optional<ipc::GuiConnection> ConnectToCore(const fs::path& ipc_dir, ipc::ConnectFailure& failure)
{
    CoreWaitTimings timings;
    timings.retry_interval = ipc::IPC_CONNECT_RETRY_INTERVAL;
    CoreWaitOutcome<CoreConnectAttempt> outcome = WaitForCore<CoreConnectAttempt>(
        [ipc_dir] { return AttemptCoreConnect(ipc_dir); },
        [](const CoreConnectAttempt& attempt) { return attempt.connection.has_value(); },
        [logged = false, retry = ipc::ConnectRetry{}](const CoreConnectAttempt& attempt,
                                                      std::chrono::seconds elapsed) mutable {
            if (retry.Next(attempt.failure, elapsed) != ipc::ConnectStep::Retry) return false;
            if (!logged) {
                GUILogPrintf("IPC: waiting for the Gridcoin core to start: %s", attempt.failure.message);
                logged = true;
            }
            return true;
        },
        timings, PACKAGE_NAME);

    if (!outcome.error.empty()) {
        GUIError("IPC: a connect attempt failed unexpectedly: %s", outcome.error);
    }
    if (outcome.canceled) {
        GUILogPrintf("IPC: stopped waiting for the Gridcoin core: canceled");
        // A connection the attempt in flight made as the wait was canceled is
        // not used.
        outcome.last.connection.reset();
    }
    if (outcome.last.connection) return std::move(outcome.last.connection);

    failure = outcome.last.failure;
    // The last attempt left no reason when it threw, or when the wait was
    // canceled as it connected.
    if (failure.message.empty()) {
        if (!outcome.error.empty()) {
            failure = {ipc::ConnectFailureKind::Handshake, "a connect attempt failed unexpectedly: " + outcome.error};
        } else if (outcome.canceled) {
            failure = {ipc::ConnectFailureKind::Handshake, "waiting for the Gridcoin core was canceled"};
        } else {
            failure = {ipc::ConnectFailureKind::Handshake, "the connect attempt gave no reason"};
        }
    }
    return std::nullopt;
}

//! The text the GUI shows for a failed connect.
static QString ConnectFailureText(const ipc::ConnectFailure& failure)
{
    switch (failure.kind) {
    case ipc::ConnectFailureKind::AlreadyAttached:
        return QObject::tr("Another Gridcoin GUI is already attached to this core. Only one GUI can attach at a "
                           "time; close the other one first.");
    case ipc::ConnectFailureKind::Timeout:
        return QObject::tr("The Gridcoin core did not answer within %1 seconds. It may be busy, or another "
                           "program may be holding its IPC connection.")
            .arg(ipc::IPC_CLIENT_HANDSHAKE_TIMEOUT.count());
    case ipc::ConnectFailureKind::NoCookie:
    case ipc::ConnectFailureKind::CookieDenied:
    case ipc::ConnectFailureKind::NotListening:
    case ipc::ConnectFailureKind::PeerRefused:
    case ipc::ConnectFailureKind::Handshake:
        break;
    } // no default case, so the compiler can warn about a kind left out
    return QObject::tr("Could not connect to the Gridcoin daemon:\n%1").arg(QString::fromStdString(failure.message));
}
#endif // ENABLE_MULTIPROCESS

//! The routing GridcoinApplication::notify gives an exception from an event
//! handler, shared with HandleGuiThreadException. Returns true when the
//! exception is a lost daemon connection, or is any exception thrown once the
//! connection is known lost (both post the quiet quit); anything else goes to
//! handleRunawayException, which does not return.
static bool RouteGuiException(std::exception& e)
{
    // Route IPC-disconnect exceptions to the silent quit rather than the
    // modal fatal-error path. Detect them two ways so we do not depend
    // solely on libmultiprocess's exact raise text:
    //   (a) that raise text ("... interrupted/called after disconnect"), and
    //   (b) the connection already being known lost -- once on_disconnect
    //       (or a prior notify()) has latched g_daemon_connection_lost, the
    //       GUI is tearing down and further proxy calls will keep throwing,
    //       so any event-handler exception in that state is disconnect fallout.
    const std::string msg{AsciiWhat(e)};
    if (IsDaemonDisconnectMessage(msg)) {
        QuitOnDaemonConnectionLost("a GUI call was interrupted by the daemon disconnecting");
        return true;
    }
    if (g_daemon_connection_lost.load()) {
        // ARM (b) -- STATE-BASED, and deliberately broader than arm (a).
        //
        // This matches on the GUI already knowing the connection is lost,
        // NOT on what was thrown. So it necessarily also catches unrelated
        // exceptions that happen to be raised in that window. That is a
        // real trade-off and it was made knowingly; the reasoning, in full,
        // because the alternative looks more "correct" at a glance:
        //
        // WHY NOT SURFACE IT (route to handleRunawayException instead)?
        // Two independent reasons, either sufficient on its own:
        //   1. handleRunawayException raises a MODAL. On a headless,
        //      remote, or unattended front end -- exactly the deployments
        //      the multiprocess split exists to serve -- a modal nobody
        //      can dismiss hangs the process forever. A GUI whose node has
        //      died must exit, not wait for a click.
        //   2. handleRunawayException then calls exit(1), which terminates
        //      WITHOUT unwinding while the capnp event-loop thread is still
        //      running. That is its own crash surface, and it is strictly
        //      worse than the clean quit below.
        //
        // WHY MATCH ON STATE RATHER THAN ONLY ON THE MESSAGE (arm (a))?
        // libmultiprocess's raise text is not a stable contract -- it is a
        // log string that upstream may reword at any time. Depending on it
        // alone would mean a future subtree update silently converts every
        // disconnect into reason 1 above. Arm (a) is the precise test; arm
        // (b) is the backstop that keeps the failure mode safe when the
        // precise test stops matching.
        //
        // WHAT WE GIVE UP, AND WHY IT IS ACCEPTABLE: a genuine bug thrown
        // in this window does not reach handleRunawayException. It is NOT
        // lost, though -- it is logged below at the DEFAULT level (not a
        // debug category), so it appears in every user's debug.log without
        // any flag. And the window is small and one-way: it opens only once
        // the daemon is already gone and the GUI is committed to shutting
        // down, so there is no user-visible session left to protect. Same
        // reasoning as interfaces::GuardNotify (src/interfaces/handler.cpp),
        // which draws the identical line for notification callbacks.
        //
        // If you are tempted to narrow this: re-read reason 1. Narrowing
        // trades a logged-but-swallowed bug for a front end that can hang
        // unattended, which is the worse failure.
        GUILogPrintf("WARN: %s: swallowed a non-disconnect exception raised after the "
                     "daemon connection was lost: %s", __func__, msg);
        // Re-post the quit as well: this arm only runs while the GUI is
        // supposed to be shutting down, so a lost first post must not
        // leave it running.
        QuitOnDaemonConnectionLost("a GUI event handler threw after the daemon disconnected");
        return true;
    }
    handleRunawayException(&e);
    return false;
}

//! QApplication subclass that contains exceptions escaping Qt event handlers.
//! In -multiprocess mode the GUI polls the node with synchronous proxy calls from
//! timers/slots; if the daemon vanishes mid-call, libmultiprocess raises "IPC
//! client method call interrupted/called after disconnect", which must not
//! propagate through Qt (Qt forbids exceptions crossing the event loop -- it is
//! undefined behavior). Treat that as the node going away and route to the same
//! silent quit as the on_disconnect callback; any genuine exception still goes to
//! handleRunawayException, exactly as the outer try/catch around exec() does.
class GridcoinApplication : public QApplication
{
public:
    using QApplication::QApplication;

    bool notify(QObject* receiver, QEvent* event) override
    {
        try {
            return QApplication::notify(receiver, event);
        } catch (std::exception& e) {
            return RouteGuiException(e);
        } catch (...) {
            handleRunawayException(nullptr);
        }
        return false;
    }
};

void HandleGuiThreadException(std::exception_ptr ep) noexcept
{
    try {
        std::rethrow_exception(ep);
    } catch (std::exception& e) {
        RouteGuiException(e);
    } catch (...) {
        handleRunawayException(nullptr);
    }
}

#ifndef WIN32
//! Self-pipe so a Unix termination signal can reach the Qt event loop. The signal
//! handler is async-signal-safe -- it only write()s one byte -- and a
//! QSocketNotifier on the read end fires on the Qt main thread and requests a
//! graceful quit (the same path QueueShutdown / on_disconnect use). This is only
//! needed in the -multiprocess GUI: the monolithic GUI runs the core in-process
//! and inherits init.cpp's HandleSIGTERM. Without it a SIGTERM/SIGINT -- e.g.
//! `kill(1)`, or the wallet control script stopping a split instance's GUI while
//! its core keeps running under systemd -- hits the default disposition and
//! hard-terminates the GUI with no teardown or final log flush.
static int g_signal_pipe[2] = {-1, -1};
//! The notifier that drains the pipe. Held so the teardown below can disable and
//! destroy it before the read end is closed (a QSocketNotifier left watching a
//! closed -- or worse, reused -- descriptor is undefined behavior).
static QSocketNotifier* g_signal_notifier = nullptr;
extern "C" void GuiTerminationSignalHandler(int)
{
    const char byte = 0;
    const ssize_t rc = ::write(g_signal_pipe[1], &byte, 1);
    (void)rc; // best-effort; nothing safe to do on failure inside a signal handler
}
//! Set O_NONBLOCK + FD_CLOEXEC on one end of the self-pipe. Returns false on any
//! fcntl failure.
static bool SetSelfPipeFdFlags(int fd)
{
    const int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl == -1 || ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) == -1) return false;
    const int fdfl = ::fcntl(fd, F_GETFD, 0);
    if (fdfl == -1 || ::fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC) == -1) return false;
    return true;
}
static void InstallGuiTerminationHandler(QCoreApplication& app)
{
    // pipe() + fcntl() rather than pipe2(O_CLOEXEC | O_NONBLOCK): pipe2() is
    // Linux/BSD-only and absent on macOS. Set non-blocking and close-on-exec on
    // both ends explicitly for portability.
    if (::pipe(g_signal_pipe) != 0) {
        GUILogPrintf("WARN: IPC: could not install the GUI termination-signal handler "
                     "(pipe failed); SIGTERM/SIGINT will hard-terminate the GUI");
        return;
    }
    if (!SetSelfPipeFdFlags(g_signal_pipe[0]) || !SetSelfPipeFdFlags(g_signal_pipe[1])) {
        GUILogPrintf("WARN: IPC: could not install the GUI termination-signal handler "
                     "(fcntl failed); SIGTERM/SIGINT will hard-terminate the GUI");
        ::close(g_signal_pipe[0]);
        ::close(g_signal_pipe[1]);
        g_signal_pipe[0] = g_signal_pipe[1] = -1;
        return;
    }
    g_signal_notifier = new QSocketNotifier(g_signal_pipe[0], QSocketNotifier::Read, &app);
    QObject::connect(g_signal_notifier, &QSocketNotifier::activated, &app, [] {
        char buf;
        while (::read(g_signal_pipe[0], &buf, 1) > 0) { /* drain */ }
        GUILogPrintf("IPC: received a termination signal; closing the GUI");
        // Made at once: a message that holds the core's stop does not hold this.
        RequestGuiQuit();
    });
    struct sigaction sa = {};
    sa.sa_handler = GuiTerminationSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGINT, &sa, nullptr);
}
//! Undo InstallGuiTerminationHandler: restore the DEFAULT SIGTERM/SIGINT
//! disposition and tear the self-pipe down. This must run the moment app.exec()
//! returns. sigaction() replaces the default disposition permanently, but the only
//! thing that acts on the delivered signal is a QSocketNotifier -- and a notifier
//! stops firing when the event loop it belongs to ends. Leaving the handler
//! installed past exec() therefore does not make teardown interruptible, it makes
//! it UNINTERRUPTIBLE: both signals get written into a pipe nobody reads, and if
//! teardown blocks (say, joining a worker against a wedged daemon) only SIGKILL
//! can stop the process -- strictly worse than the default disposition this
//! feature replaced. Idempotent, and a no-op when installation never happened.
static void RemoveGuiTerminationHandler()
{
    if (g_signal_pipe[0] == -1 && g_signal_pipe[1] == -1) return;

    // Disarm FIRST, so a signal racing this teardown takes the default action
    // rather than write()ing to a descriptor that is about to be closed (and
    // possibly reused by an unrelated open() during the rest of teardown).
    struct sigaction sa = {};
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGINT, &sa, nullptr);

    if (g_signal_notifier) {
        g_signal_notifier->setEnabled(false);
        delete g_signal_notifier; // on the GUI thread; also unparents it from `app`
        g_signal_notifier = nullptr;
    }

    ::close(g_signal_pipe[1]);
    ::close(g_signal_pipe[0]);
    g_signal_pipe[0] = g_signal_pipe[1] = -1;
}
#else
//! Windows installs no POSIX signal handler (WinShutdownMonitor handles WM_CLOSE),
//! so there is nothing to restore -- but the call site stays unconditional.
static void RemoveGuiTerminationHandler() {}
#endif // !WIN32

//! The multiprocess GUI's log-archive worker (see the timer in StartGridcoinQt).
//! At most one pass ever runs -- g_gui_archive_running is the gate -- so a single
//! handle is enough. It is deliberately JOINABLE rather than detached: archive()
//! does a close-rename-reopen plus gzip, so a process exit landing in the middle
//! of one leaves the GUI log half-renamed. File scope so the teardown at the end
//! of StartGridcoinQt can reap it; the monolithic build never starts one, leaving
//! this a permanent no-op there.
static std::atomic<bool> g_gui_archive_running{false};
//! Stands in for the core's GUI state cache when the core runs none: the GUI
//! keeps the state it shows at startup, as no snapshot ever arrives.
class NoGuiState : public interfaces::GuiState
{
public:
    interfaces::GuiStateSnapshot current() override { return {}; }
    std::unique_ptr<interfaces::Handler> handleChanged(ChangedFn) override
    {
        return interfaces::MakeCleanupHandler([] {});
    }
    void requestUpdate() override {}
    void requestMRCQuote(CAmount, uint64_t) override {}
    std::unique_ptr<interfaces::Handler> handleMRCQuote(MRCQuoteFn) override
    {
        return interfaces::MakeCleanupHandler([] {});
    }
};

static std::thread g_gui_archive_thread;

//! Reap the log-archive worker. Safe to call more than once and when none was ever
//! started; must be called on a path that runs before the process exits.
static void JoinGuiArchiveThread()
{
    if (g_gui_archive_thread.joinable()) {
        g_gui_archive_thread.join();
    }
}

int GuiMain(int argc, char* argv[], GuiFrontEndFactory make_frontend)
{
    SetProcessNonDumpable();

    // Before any use of OpenSSL or libcurl, in this thread or another: the
    // first OpenSSL initialisation call in the process decides whether
    // openssl.cnf is read, and this one says it is not.
    const util::TlsLibrariesScope tls_libraries;

#ifdef WIN32
    // A GUI started with administrator rights gives them up before it creates the application or
    // reads anything, so that the core it hosts never runs with them: it starts itself again under
    // a restricted copy of its token, shows no window, and exits with the copy's exit code. The
    // refusal of an elevated multiprocess GUI further down stays for a token this could not lower.
    {
        const util::winadmin::StartOutcome start =
            util::winadmin::GiveUpAdminRights(/*service=*/false, /*rpc_client=*/false,
                                              /*report_permissions=*/false);
        if (start.kind == util::winadmin::StartOutcome::Kind::Exited) return static_cast<int>(start.exit_code);
        if (start.kind == util::winadmin::StartOutcome::Kind::Refused) {
            tfm::format(std::cerr, "%s\n", start.refusal);
            // The one case that creates an application with the rights the GUI was started with,
            // only to show why it stops.
            QApplication refusal_app(argc, argv);
            QMessageBox::critical(nullptr, PACKAGE_NAME, QString::fromStdString(start.refusal));
            return EXIT_FAILURE;
        }
    }

    util::WinCmdLineArgs winArgs;
    std::tie(argc, argv) = winArgs.get();
#endif

    // Before anything can create a file -- see the same call in
    // gridcoinresearchd.cpp. The GUI reaches InitLogging() and, in the monolithic
    // build, the settings file by a different route but creates the same artifacts.
    util::SetOwnerOnlyUmask();

    // Reinit default timer to ensure it is zeroed out at the start of GuiMain().
    g_timer.InitTimer("default", false);

    SetupEnvironment();
    util::ThreadSetInternalName("gridcoinresearch-main");

    SetupServerArgs();
    SetupUIArgs(gArgs);

    // Note every function above the InitLogging() call must use tfm::format or similar.

    // Command-line options take precedence:
    // Before this would of been done in main then config file loaded.
    // We will load config file here as well.
    std::string error;
    // This is required to delay the exit until after the init of the Qt app, so a dialog can be raised, otherwise
    // this is effectively a silent failure, because most people running the GUI app are running it from an icon,
    // and won't see the output to std error.
    bool command_line_parse_failure = !gArgs.ParseParameters(argc, argv, error);

    /** Check mainnet config file first in case testnet is set there and not in command line args **/
    SelectParams(CBaseChainParams::MAIN);

#ifdef Q_OS_WIN
    // Use Qt's built-in FreeType rendering engine to display text on Windows.
    // We use the Inter font's OpenType format which doesn't render clearly on
    // Windows in Qt applications with the default engine. The TrueType format
    // works fine in either case, but the OpenType appearance is more legible.
    // Apply this before instantiating QApplication. This environment variable
    // configures the option for Qt's Windows integration plugin which doesn't
    // have a C++ API.
    //
    if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "windows:fontengine=freetype");
    }
#endif

    // Generate high-dpi pixmaps. This is now wrapped by a macro conditional because these are always
    // on for Qt 6.0+ and are deprecated.
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    QApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);
    QCoreApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
#else
    // QT6: Disable scale factor rounding. This ensures that if a user manually
    // sets QT_FONT_DPI or uses fractional scaling, icons/windows scale smoothly.
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
#endif
    // Initiate the app here to support choosing the data directory.
    Q_INIT_RESOURCE(bitcoin);
    Q_INIT_RESOURCE(bitcoin_locale);

    RegisterMetaTypes();
    GridcoinApplication app(argc, argv);
    std::unique_ptr<GuiFrontEnd> frontend = make_frontend();
    g_frontend = frontend.get();
    // Declared after frontend, so it is destroyed first: g_frontend is cleared
    // before the front end dies, on every return.
    struct FrontEndRegistration {
        ~FrontEndRegistration() { g_frontend = nullptr; }
    } frontend_registration;

    // QtConcurrent tasks call into the core on the global pool's threads (the About
    // dialog's version check, the poll table's refresh), and a pool thread ends by
    // default after 30 s idle: at any moment, so also while the connection to the core
    // is being destroyed, which a thread that has made IPC calls must not do (see
    // GuiIpcWorker). With no expiry they end only when ~QCoreApplication deletes the
    // pool, after node_connection, declared after `app`, is gone; the teardown waits
    // for the pool's tasks without ending its threads. Set before the pool starts a
    // thread: the timeout applies only to threads started after it is set.
    QThreadPool::globalInstance()->setExpiryTimeout(-1);

#if defined(WIN32) && defined(QT_GUI)
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif

    // We notify the user here and exit the application from the command line parse failure above. This is the earliest
    // a dialog can be raised, and is the latest that is safe if the command line is not parseable.
    if (command_line_parse_failure) {
        tfm::format(std::cerr, "Error parsing command line arguments: %s\n", error);
        QMessageBox::critical(nullptr, PACKAGE_NAME, QObject::tr("Error: Cannot parse command line arguments. Please "
                                                                     "check the arguments and ensure they are valid and "
                                                                     "formatted correctly: \n\n")
                                                     + QString::fromStdString(error));
        return EXIT_FAILURE;
    }

    // Refuse to run under a debugger or tracer unless the developer override is set. The dialog is the earliest
    // place this can be shown. The override warning is logged once logging is up, below.
    bool debug_tracer_override = false;
    std::optional<std::string> tracer_warning;
    {
        const std::optional<int> tracer_pid = ReadOwnTracerPid();
        tracer_warning = TracerStateWarning(tracer_pid, TracerCheckSupported());
        switch (DecideTracer(tracer_pid, gArgs.GetBoolArg("-debugallowtracer", false))) {
        case TracerVerdict::Refuse: {
            const std::string msg = strprintf("A debugger or tracer (pid %d) is attached to this process; refusing "
                                              "to start. See doc/developer-notes.md if you are debugging.",
                                              *tracer_pid);
            tfm::format(std::cerr, "%s\n", msg.c_str());
            QMessageBox::critical(nullptr, PACKAGE_NAME, QString::fromStdString(msg));
            return EXIT_FAILURE;
        }
        case TracerVerdict::StartDumpableForDebugging:
            SetProcessDumpableForDebugging();
            debug_tracer_override = true;
            break;
        case TracerVerdict::Start:
            break;
        }
    }

    // Show help message immediately after parsing command-line options (for "-lang") and setting locale,
    // but before showing splash screen.
    if (HelpRequested(gArgs))
    {
        GUIUtil::HelpMessageBox help;

        QSize size = GRC::ScaleSize((QPaintDevice *) &help, 550);

        QSpacerItem* horizontalSpacer = new QSpacerItem(size.width(), 0, QSizePolicy::Minimum, QSizePolicy::Expanding);
        QGridLayout* layout = (QGridLayout*) help.layout();
        layout->addItem(horizontalSpacer, layout->rowCount(), 0, 1, layout->columnCount());

        help.showAndPrint();
        return EXIT_SUCCESS;
    }

    if (gArgs.IsArgSet("-version"))
    {
        tfm::format(std::cout, "%s", "Version: " + VersionMessage());
        QMessageBox::information(nullptr, PACKAGE_NAME, QString::fromStdString("Version: " + VersionMessage()));

        return EXIT_SUCCESS;
    }

    // Application identification (must be set before OptionsModel is initialized,
    // as it is used to locate QSettings)
    app.setOrganizationName("Gridcoin");
    //XXX app.setOrganizationDomain("");
    if(gArgs.GetBoolArg("-testnet")) // Separate UI settings for testnet
        app.setApplicationName("Gridcoin-Qt-testnet");
    else
        app.setApplicationName("Gridcoin-Qt");

#ifdef Q_OS_MACOS
    // The login item cannot carry arguments, so the launch mode is remembered
    // from the last command line that set it. Before the config files are read,
    // so only command-line values count as set.
    QSettings launch_settings;
    GUIUtil::ApplyPersistedLaunchMode(launch_settings, gArgs);
#endif

#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    // Apply Qt's built-in "Fusion" theme as the application's base styles to
    // normalize layout discrepancies between platforms and fix some high-DPI
    // scaling issues on Windows. Gridcoin uses highly-customized stylesheets
    // which obscure most of the platform's styles anyway. That said, respect
    // the presence of Qt's "-style" option to bypass this if necessary. Skip
    // the override on Linux for now so that a user's window manager Qt theme
    // comes through for widgets without an explicit application style.
    //
    if (!gArgs.IsArgSet("-style")) {
        app.setStyle("Fusion");
    }
#endif

    // Install global event filter that makes sure that long tooltips can be word-wrapped
    app.installEventFilter(new GUIUtil::ToolTipToRichTextFilter(TOOLTIP_WRAP_THRESHOLD, &app));

    // Install global event filter that suppresses help context question mark
    app.installEventFilter(new GUIUtil::WindowContextHelpButtonHintFilter(&app));

    // Early LIMITED local read of the two pre-Intro GUI-local args (-lang, -datadir)
    // straight from QSettings -- see EarlyReadGuiLangAndDatadir(). The translator
    // (installed just below) needs -lang, and the Intro datadir dialog needs
    // -datadir. The full OptionsModel is deliberately NOT built here: in the split
    // build its core-state references (m_node / m_sidestake_manager) are bound to
    // the remote node's Init, which cannot exist until the datadir is chosen (by
    // Intro, below) and the connection is made -- so OptionsModel is constructed
    // later, after that connect (search "OptionsModel optionsModel").
    EarlyReadGuiLangAndDatadir();

    // Get desired locale (e.g. "de_DE") from command line or use system locale
    QString lang_territory = QString::fromStdString(gArgs.GetArg("-lang", QLocale::system().name().toStdString()));
    QString lang = lang_territory;
    // Convert to "de" only by truncating "_DE"
    lang.truncate(lang_territory.lastIndexOf('_'));

    QTranslator qtTranslatorBase, qtTranslator, translatorBase, translator;
    // Load language files for configured locale:
    // - First load the translator for the base language, without territory
    // - Then load the more specific locale translator

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    QString transPath = QLibraryInfo::path(QLibraryInfo::TranslationsPath);
#else
    QString transPath = QLibraryInfo::location(QLibraryInfo::TranslationsPath);
#endif

    // Load e.g. qt_de.qm
    if (qtTranslatorBase.load("qt_" + lang, transPath))
        app.installTranslator(&qtTranslatorBase);

    // Load e.g. qt_de_DE.qm
    if (qtTranslator.load("qt_" + lang_territory, transPath))
        app.installTranslator(&qtTranslator);

    // Load e.g. bitcoin_de.qm (shortcut "de" needs to be defined in bitcoin.qrc)
    if (translatorBase.load(lang, ":/translations/"))
        app.installTranslator(&translatorBase);

    // Load e.g. bitcoin_de_DE.qm (shortcut "de_DE" needs to be defined in bitcoin.qrc)
    if (translator.load(lang_territory, ":/translations/"))
        app.installTranslator(&translator);

    // Now that settings and translations are available, ask user for data directory
    bool did_show_intro = false;
    // In -multiprocess the core (a separate gridcoinresearchd) owns the datadir --
    // the node.sock the GUI connects to lives in it -- so datadir selection is a
    // core-setup concern, not a GUI first-run concern. Skip the Intro chooser here;
    // the GUI takes the datadir from -datadir/default and connects. A missing
    // node.sock then yields the existing "could not connect to the daemon" error
    // rather than a chooser that could pick a datadir the core is not serving.
    if (!gArgs.GetBoolArg("-multiprocess", false) && !Intro::showIfNeeded(did_show_intro)) {
        return EXIT_SUCCESS;
    }

    // Fail with a clear message if the data directory cannot be accessed or created
    // (wrong permissions, or a -datadir this user cannot read -- e.g. pointing the GUI
    // at another user's datadir). GetDataDirPath now returns an empty path on such
    // failures instead of throwing; without this check the process would abort silently
    // in the config read below, before any window or dialog exists.
    //
    // Exception: an ABSOLUTE -conf is read independently of the default datadir and may
    // itself set an accessible datadir=, so an inaccessible default must not pre-empt it
    // here. In that case defer to the post-config checks below (CheckDataDirOption and the
    // empty-path guard before LockDirectory), which run once the config -- and thus the
    // effective datadir -- is known and still fail cleanly.
    const std::string conf_arg = gArgs.GetArg("-conf", "");
    const bool conf_is_absolute = !conf_arg.empty() && fs::path(conf_arg).is_absolute();
    if (!conf_is_absolute && GetDataDir(/*fNetSpecific=*/true).empty()) {
        const std::string dd = gArgs.GetArg("-datadir", "");
        ThreadSafeMessageBox(strprintf("Error: cannot access the data directory %s.\n",
                                       dd.empty() ? std::string("(default location)") : dd),
                "", CClientUIInterface::ICON_ERROR | CClientUIInterface::BTN_OK | CClientUIInterface::MODAL);
        QMessageBox::critical(nullptr, PACKAGE_NAME,
                QObject::tr("Error: Cannot access the data directory. Check that it exists and that you "
                            "have permission to read and write it."));
        return EXIT_FAILURE;
    }

    std::string error_msg;

    if (!gArgs.ReadConfigFiles(error_msg, true)) {
        // The reason, when ReadConfigFiles gives one, follows the general message.
        const std::string reason = error_msg.empty() ? "" : "\n\n" + error_msg;
        ThreadSafeMessageBox(strprintf("Error reading configuration file.%s\n", reason),
                "", CClientUIInterface::ICON_ERROR | CClientUIInterface::BTN_OK | CClientUIInterface::MODAL);
        QMessageBox::critical(nullptr, PACKAGE_NAME, QObject::tr("Error: Cannot read configuration file. Please check the "
                                                                 "path and format of the file.")
                                                         + QString::fromStdString(reason));
        return EXIT_FAILURE;
    }

    // The -multiprocess flag may itself come from the config file, so it is decided after the first read. In that
    // mode the GUI's own options come from its command line or the GUI settings, never from the data directory's
    // config file, which the core shares.
    const bool multiprocess_gui = gArgs.GetBoolArg("-multiprocess", false);

    // The decision is final. A per-network config file read later cannot change it, so pin it for every later
    // reader of the option, including the ones outside this function.
    gArgs.ForceSetArg("-multiprocess", multiprocess_gui ? "1" : "0");

    // Ignores the GUI-only options a configuration file sets, and refuses -resetblockchaindata from any source,
    // the only option the multiprocess GUI refuses. Run after each read of the configuration files.
    auto refuse_multiprocess_gui_args = [&]() {
        if (!multiprocess_gui) return false;

        IgnoreGuiOnlyConfigArgs(gArgs);

        if (const auto err = MultiprocessGuiArgError(gArgs)) {
            tfm::format(std::cerr, "%s\n", err->c_str());
            QMessageBox::critical(nullptr, PACKAGE_NAME,
                                  QObject::tr("The multiprocess GUI cannot start: %1").arg(QString::fromStdString(*err)));
            return true;
        }

        return false;
    };

    if (refuse_multiprocess_gui_args()) return EXIT_FAILURE;

#if defined(WIN32) && defined(ENABLE_MULTIPROCESS)
    // The core's identity check admits a GUI at Medium integrity only, so an elevated multiprocess GUI would be
    // refused at connect. Say so here, before anything connects. Both the token's elevation and its integrity
    // level are read: the core decides on the level, and a token above Medium need not say it is elevated. The
    // core's refusal does not depend on this: what cannot be read counts as not elevated, and the core decides.
    if (multiprocess_gui) {
        bool token_elevated = false;
        uint32_t integrity_rid = ipc::win::INTEGRITY_MEDIUM_RID;
        try {
            token_elevated = util::winacl::CurrentTokenIsElevated();
        } catch (const std::exception& e) {
            tfm::format(std::cerr, "Could not tell whether this process runs elevated: %s\n", AsciiWhat(e));
        }
        try {
            integrity_rid = util::winacl::CurrentTokenIntegrityRid();
        } catch (const std::exception& e) {
            tfm::format(std::cerr, "Could not read this process's integrity level: %s\n", AsciiWhat(e));
        }
        if (ipc::win::AboveMediumOrElevated(token_elevated, integrity_rid)) {
            const QString text = QObject::tr("The Gridcoin wallet must not run as administrator in multiprocess mode. "
                                             "Start it from a normal (not elevated) session. This happens only when "
                                             "Gridcoin could not give up the administrator rights it was started with.");
            tfm::format(std::cerr, "%s\n", text.toStdString());
            QMessageBox::critical(nullptr, PACKAGE_NAME, text);
            return EXIT_FAILURE;
        }
    }
#endif

    // Do this to pickup -testnet / -regtest from the command line.
    SelectParams(gArgs.GetChainName());

    // Determine availability of data directory and parse gridcoinresearch.conf
    // Do not call GetDataDir(true) before this step finishes
    if (!CheckDataDirOption()) {
        std::string datadir_display = fsbridge::LongPathString(fs::path(gArgs.GetArg("-datadir", "")));
        ThreadSafeMessageBox(strprintf("Specified data directory \"%s\" does not exist.\n", datadir_display),
                             "", CClientUIInterface::ICON_ERROR | CClientUIInterface::BTN_OK | CClientUIInterface::MODAL);
        QMessageBox::critical(nullptr, PACKAGE_NAME,
            QObject::tr("Error: Specified data directory \"%1\" does not exist.")
                              .arg(QString::fromStdString(datadir_display)));
        return EXIT_FAILURE;
    }

    // This check must be done before logging is initialized or the config file is read. We do not want another
    // instance writing into an already running Gridcoin instance's logs. This is checked in init too,
    // but that is too late.
    fs::path dataDir = GetDataDir();

    // Now that the actual chain is selected, re-verify the (network-specific) datadir is
    // usable -- the earlier check ran under mainnet. An empty path means it could not be
    // accessed/created; bail cleanly rather than LockDirectory("") in the CWD below.
    if (dataDir.empty()) {
        ThreadSafeMessageBox(strprintf("Error: cannot access the data directory %s.\n",
                                       gArgs.GetArg("-datadir", "").empty() ? std::string("(default location)") : gArgs.GetArg("-datadir", "")),
                "", CClientUIInterface::ICON_ERROR | CClientUIInterface::BTN_OK | CClientUIInterface::MODAL);
        QMessageBox::critical(nullptr, PACKAGE_NAME,
                QObject::tr("Error: Cannot access the data directory. Check that it exists and that you "
                            "have permission to read and write it."));
        return EXIT_FAILURE;
    }

    // In multiprocess mode the core runs in a separate gridcoinresearchd, which
    // owns the datadir and already holds this lock; the GUI runs no core, so it
    // must not contend for the lock (it would always fail against the running
    // daemon). The short-circuit skips LockDirectory entirely in that mode.
    if (!multiprocess_gui && !LockDirectory(dataDir, ".lock", false)) {
        std::string str = strprintf(_("Cannot obtain a lock on data directory %s. %s is probably already running "
                                      "and using that directory."),
                                    dataDir, PACKAGE_NAME);
        ThreadSafeMessageBox(str, _("Gridcoin"), CClientUIInterface::BTN_OK | CClientUIInterface::MODAL);
        QMessageBox::critical(nullptr, PACKAGE_NAME,
            QObject::tr("Error: Cannot obtain a lock on the specified data directory. "
                        "An instance is probably already using that directory."));

        return EXIT_FAILURE;
    }

    // Reread config file after correct chain is selected
    if (!gArgs.ReadConfigFiles(error, true)) {
        ThreadSafeMessageBox(strprintf("Error reading configuration file: %s\n", error),
                "", CClientUIInterface::ICON_ERROR | CClientUIInterface::BTN_OK | CClientUIInterface::MODAL);
        QMessageBox::critical(nullptr, PACKAGE_NAME,
            QObject::tr("Error: Cannot parse configuration file: %1.").arg(QString::fromStdString(error)));
        return EXIT_FAILURE;
    }

    // The per-network configuration file was read too: ignore its GUI-only options and refuse
    // -resetblockchaindata again.
    if (refuse_multiprocess_gui_args()) return EXIT_FAILURE;

    // In -multiprocess mode the core owns gridcoinsettings.json: it reads and writes the file and announces every
    // change, and the GUI reaches each setting through interfaces::Node. So the GUI does not open the file: a copy
    // read here would go stale, and writing it back would race the core's own writes and could revert a change
    // the core had just made. The monolithic GUI is the node, so it initializes the settings as the daemon does.
    if (!multiprocess_gui && !gArgs.InitSettings(error)) {
        ThreadSafeMessageBox(strprintf("Error initializing settings.\n"),
                "", CClientUIInterface::ICON_ERROR | CClientUIInterface::BTN_OK | CClientUIInterface::MODAL);
        QMessageBox::critical(nullptr, PACKAGE_NAME,
                              QObject::tr("Error initializing settings: %1").arg(QString::fromStdString(error)));
        return EXIT_FAILURE;
    }

    // NOTE: OptionsModel is not constructed yet (see below, after the node
    // connection), so optionsModel.readNodeSettings() / migrateCoreSettings() are
    // deferred to right after that construction rather than run here.

#ifdef ENABLE_MULTIPROCESS
    // In -multiprocess mode the GUI and the node are separate processes sharing a
    // data directory, and they must NOT write the same log file. The node rotates
    // its debug log by renaming it (BCLog::Logger::archive), which would orphan a
    // second writer's open fd -- the GUI's lines would then trail into the renamed,
    // soon-unlinked file rather than the live one -- and on Windows the node's
    // rename would be blocked outright while the GUI holds the file open. So the GUI
    // logs to its OWN file. InitLogging() (below) reads -debuglogfile and opens the
    // log (it calls StartLogging), so the redirect has to happen HERE, before it:
    // compute the GUI path, refuse a same-file override, and force -debuglogfile to
    // the GUI file for this (GUI) process only. InitLogging then opens/shrinks the
    // GUI file exactly as it would the node's. The node is a separate process and
    // keeps its own -debuglogfile.
    if (multiprocess_gui) {
        const fs::path node_log = AbsPathForConfigVal(gArgs.GetArg("-debuglogfile", DEFAULT_DEBUGLOGFILE));
        const fs::path gui_log = gArgs.IsArgSet("-guilogfile")
            ? AbsPathForConfigVal(fs::path(gArgs.GetArg("-guilogfile", "")))
            : DeriveGuiLogPath(node_log);

        if (gui_log == node_log) {
            const std::string msg = strprintf(
                "The GUI and the Gridcoin daemon cannot share the log file %s in -multiprocess mode. "
                "Set -guilogfile to a different path, or unset it to use the default (%s).",
                node_log.string(), DeriveGuiLogPath(node_log).string());
            // Logging is not up yet, so report to stderr as well as a dialog.
            tfm::format(std::cerr, "%s\n", msg.c_str());
            QMessageBox::critical(nullptr, PACKAGE_NAME, QString::fromStdString(msg));
            return EXIT_FAILURE;
        }

        gArgs.ForceSetArg("-debuglogfile", gui_log.string());
    }
#endif

    if (multiprocess_gui) {
        // The GUI's log file is opened without following a symlink, hard link or FIFO, and a string that comes
        // from the core cannot start a new line in it.
        LogInstance().m_secure_open = true;
        LogInstance().m_escape_newlines = true;
        // Each directory below the data directory on the way to the log and its archive is checked.
        LogInstance().m_secure_root = GetDataDir(/*fNetSpecific=*/false);
    }

    // Initialize logging as early as possible.
    InitLogging();
    LogNonDumpableStatus();
#ifdef WIN32
    if (util::winadmin::StartedByAdminDrop()) LogPrintf("%s", util::winadmin::STARTED_WITHOUT_ADMIN_RIGHTS);
#endif
    if (tracer_warning) {
        LogPrintf("%s", *tracer_warning);
    }
    if (debug_tracer_override) {
        LogPrintf("WARNING: -debugallowtracer is set: this process is dumpable and may be traced");
    }

    if (multiprocess_gui && LogInstance().m_file_open_failed) {
        QMessageBox::warning(nullptr, PACKAGE_NAME,
            QObject::tr("The GUI log file %1 could not be opened safely (it or a directory above it is a link, "
                        "is not a regular file of yours, or is not accessible). The GUI will run without a log file.")
                .arg(QString::fromStdString(LogInstance().m_file_path.string())));
    }

    // Do this early as we don't want to bother initializing if we are just calling IPC
    ipcScanRelay(argc, argv);

    if (multiprocess_gui) {
        if (const auto err = MultiprocessGuiArgError(gArgs)) {
            GUILogPrintf("%s", *err);
            QMessageBox::critical(nullptr, PACKAGE_NAME,
                                  QObject::tr("The multiprocess GUI cannot start: %1").arg(QString::fromStdString(*err)));
            return EXIT_FAILURE;
        }
    }

    // Check to see if the user requested to reset blockchain data -- We allow on testnet.
    if (gArgs.IsArgSet("-resetblockchaindata"))
    {
        GRC::Upgrade resetblockchain;

        if (resetblockchain.ResetBlockchainData())
            GUILogPrintf("ResetBlockchainData: success");

        else
        {
            GUILogPrintf("ResetBlockchainData: failed to clean up blockchain data");

            std::string inftext = resetblockchain.ResetBlockchainMessages(resetblockchain.CleanUp);

            ThreadSafeMessageBox(inftext, _("Gridcoin"), CClientUIInterface::BTN_OK | CClientUIInterface::MODAL);
            QMessageBox::critical(nullptr, PACKAGE_NAME, QString::fromStdString(inftext));

            return EXIT_FAILURE;
        }
    }

    // --- Process Init: local monolith, or the remote node over IPC -------------
    // gui_node is a LOCAL node used ONLY for the GUI's own shutdown wiring
    // (WinShutdownMonitor + StartGridcoinQt's handleInitShutdown). It stays local
    // deliberately: routing handleInitShutdown over IPC would turn a daemon stop
    // into a core->GUI "shutdown-imminent" push, which is out of scope -- the split
    // GUI quits on the socket disconnect (#3227), not on a remote notification.
    // local_init IS the interface_init in the monolithic build (and provides the
    // LOCAL gui_node above).
    std::unique_ptr<interfaces::Init> local_init = interfaces::MakeGridcoinInit();
    std::unique_ptr<interfaces::Node> gui_node = local_init->makeNode();

#if defined(WIN32)
    // Windows session-end (WM_QUERYENDSESSION/WM_ENDSESSION) -> in the monolith,
    // request shutdown through the LOCAL node (see gui_node note above); in the
    // split GUI, quit directly (BitcoinGUI::requestQuitForSessionEnd). Installed
    // well before app.exec(), soon enough to catch session-end.
    app.installNativeEventFilter(new WinShutdownMonitor(*gui_node, multiprocess_gui));
#endif

    // interface_init is the Init the data models consume core state through: the
    // remote node's in the split build, the local one in the monolith. OptionsModel
    // is built from it too (its m_node / m_sidestake_manager), so its core-state
    // getters/setters reach the daemon over IPC in the split build; OptionsModel's
    // QSettings-backed GUI-local prefs are unaffected by that.
    interfaces::Init* interface_init = local_init.get();
    GuiIpcInfo ipc_info;
    const bool multiprocess = multiprocess_gui;

    // Mark this, the Qt main thread, so that a DEBUG_LOCKORDER build reports any
    // cs_main taken on it (sync.h). Only the monolithic build: a -multiprocess
    // GUI runs no core and has no cs_main of its own to take. The mode is known
    // only here, after the arguments are parsed, which is why the mark is not
    // beside the thread name above.
    if (!multiprocess) MarkGuiThread();

    // The threads the GUI calls into the core on when the GUI thread must not wait, one
    // for each GuiIpcWorker::Role. Declared before node_connection, so they are joined
    // only after the connection is gone: a thread that has made IPC calls must not exit
    // while its connection may be destroyed (see GuiIpcWorker). The connect attempts
    // below run on the modal one. Each starts its thread when it is first given a job.
    GuiIpcWorker modal_worker(GuiIpcWorker::Role::Modal);
    GuiIpcWorker coin_load_worker(GuiIpcWorker::Role::CoinLoad);
#ifdef ENABLE_MULTIPROCESS
    std::optional<ipc::GuiConnection> node_connection;
    if (multiprocess)
    {
        // Connect to the separately-started daemon (moved here from StartGridcoinQt
        // so OptionsModel can be built from the remote Init), waiting for one that
        // is still starting. Logging is up (InitLogging above), so failures land
        // in the GUI log file.
        ipc::ConnectFailure connect_failure;
        node_connection = ConnectToCore(ipc::GetIpcDir(), connect_failure);
        if (!node_connection)
        {
            GUIError("IPC: could not connect to the Gridcoin daemon: %s", connect_failure.message);
            QMessageBox::critical(nullptr, PACKAGE_NAME, ConnectFailureText(connect_failure));
            return EXIT_FAILURE;
        }
        interface_init = node_connection->init.get();

        // GUI-side identity binding (prompt / -autotrustidentity / exit). Needs
        // only QSettings -- no main window -- so it runs here. The git_commit
        // mixed-build banner needs the window, so its data is handed to
        // StartGridcoinQt (which shows it) rather than acted on here.
        if (!ResolveNodeIdentity(node_connection->handshake))
        {
            return EXIT_FAILURE;
        }
        // Gather the IPC connection facts for the About dialog (and the mixed-build
        // banner). This is the -multiprocess split build, so the section is active.
        const interfaces::BuildInfo local_build = ipc::GetLocalBuildInfo();
        const interfaces::BuildInfo& node_build = node_connection->handshake.remote_build;
        const interfaces::NodeIdentity& node_ident = node_connection->handshake.remote_ident;
        ipc_info.active = true;
        ipc_info.core_other_account = node_connection->core_other_account;
        ipc_info.gui_version = QString::fromStdString(local_build.git_commit);
        ipc_info.node_version = QString::fromStdString(node_build.git_commit);
        ipc_info.node_built_at = QString::fromStdString(node_build.built_at);
        ipc_info.ipc_schema = QStringLiteral("%1.%2").arg(node_build.schema_major).arg(node_build.schema_minor);
        ipc_info.ipc_protocol = QString::number(node_build.protocol_version);
        ipc_info.socket_path = GUIUtil::boostPathToQString(ipc::GetIpcDir() / "node.sock");
        // Raw token (empty = unavailable); the dialog renders the empty case.
        ipc_info.node_identity = QString::fromStdString(node_ident.identity_token);
        ipc_info.network = QString::fromStdString(node_ident.network);
        if (!gArgs.GetBoolArg("-nobuildwarn", false))
        {
            for (const ipc::SoftWarn w : node_connection->handshake.soft)
            {
                if (w == ipc::SoftWarn::GitCommitMismatch)
                {
                    ipc_info.git_commit_mismatch = true;
                }
            }
        }
    }
#else
    if (multiprocess)
    {
        GUIError("IPC: -multiprocess requested but this build has no multiprocess (IPC) support");
        QMessageBox::critical(nullptr, PACKAGE_NAME,
                QObject::tr("This build was compiled without multiprocess (IPC) support."));
        return EXIT_FAILURE;
    }
#endif

    // Build OptionsModel from interface_init (the REMOTE node's Init in the split
    // build): its core-state node + sidestake manager go over IPC to the daemon.
    // Its QSettings-backed GUI-local preferences are read exactly as before. The
    // makeX / migrateCoreSettings calls are IPC round-trips in the split build; if
    // the daemon drops here (after a successful connect) libmultiprocess throws, and
    // GuiMain() has no enclosing try (unlike StartGridcoinQt, which the models used
    // to live inside), so wrap them and exit gracefully rather than std::terminate.
    // optionsModel is heap-allocated only so it can be declared before the try and
    // outlive it for the StartGridcoinQt call below.
    std::unique_ptr<interfaces::SideStakeManager> sidestake_manager;
    std::unique_ptr<interfaces::Node> options_node;
    std::unique_ptr<OptionsModel> optionsModel;
    try
    {
        sidestake_manager = interface_init->makeSideStakeManager();
        options_node = interface_init->makeNode();
        optionsModel = std::make_unique<OptionsModel>(*options_node, *sidestake_manager);
        // The core's file paths, as the core sees them, for "Open debug log"
        // and "Open config" (in the monolith they are this process's own).
        ipc_info.core_paths = options_node->getCorePaths();
        // Per-node QSettings prefs (the datadir is finalized now) + the one-time
        // migration of reservebalance / update-check from Gridcoin-Qt.conf into
        // the core read-write settings (the daemon's, over IPC, in the split
        // build). Proxy and UPnP need the wallet passphrase and move later, once
        // the main window is shown (migrateElevatedCoreSettings).
        optionsModel->readNodeSettings();
        optionsModel->migrateCoreSettings();
        // The monolith's core has not started yet. The proxy and UPnP an earlier
        // version kept are applied for this run, as that version applied them,
        // so the first start does not connect without the proxy while the
        // passphrase to move them is still to be asked. This widens nothing the
        // config file does not: the monolith runs in the account that writes it.
        if (!multiprocess) {
            for (const auto& [name, value] : optionsModel->legacyNetworkSettingsForThisRun()) {
                gArgs.SoftSetArg("-" + name, value);
            }
        }
    }
    catch (const std::exception& e)
    {
        // In the split build the wrapped calls are IPC round-trips, so a throw here
        // is almost always the daemon dropping after the connect; in the monolith
        // they are in-process, so report a generic startup error instead of a
        // misleading "lost the daemon connection".
        if (multiprocess)
        {
            GUIError("IPC: lost the daemon connection during GUI startup: %s", AsciiWhat(e));
            QMessageBox::critical(nullptr, PACKAGE_NAME,
                    QObject::tr("Lost connection to the Gridcoin daemon during startup:\n%1")
                        .arg(QString::fromStdString(AsciiWhat(e))));
        }
        else
        {
            GUILogPrintf("Error during GUI startup: %s", AsciiWhat(e));
            QMessageBox::critical(nullptr, PACKAGE_NAME,
                    QObject::tr("An error occurred during startup:\n%1")
                        .arg(QString::fromStdString(AsciiWhat(e))));
        }
        return EXIT_FAILURE;
    }

    /** Start Qt as normal before it was moved into this function **/
    bool core_started = false;
    bool startup_messages_read = true;
    const int gui_exit_code =
        StartGridcoinQt(argc, argv, app, *optionsModel, *gui_node, interface_init, ipc_info, *frontend,
                        core_started, startup_messages_read);

    // We received a request to remove blockchain data so client user can start to sync from 0
    // A message the user did not close counts as a stop: the data goes only after its reason was read.
    const UpgradeQt::ResetAction reset_action =
        UpgradeQt::DecideReset(fResetBlockchainRequest, core_started, StopWasRequested() || !startup_messages_read);

    if (reset_action == UpgradeQt::ResetAction::Keep)
    {
        GUILogPrintf("A reset of the blockchain data was requested during the start, and the wallet was asked to "
                     "stop or a message was not closed. The data is kept; the next start checks it again.");
    }

    else if (reset_action != UpgradeQt::ResetAction::None)
    {
        UpgradeQt resetblockchain;

        // Release LevelDB file handles on Windows so we can remove the old
        // blockchain files:
        //
        // We should really close it in Shutdown() when the main application
        // exits. Before we can do that, we need to solve an old outstanding
        // conflict with the behavior of "-daemon" on Linux that prematurely
        // closes the DB when the process forks.
        //
        CTxDB().Close();

        if (resetblockchain.ResetBlockchain(app, reset_action == UpgradeQt::ResetAction::Delete))
            GUILogPrintf("ResetBlockchainData: success");

        else
            GUILogPrintf("ResetBlockchainData: failed");
    }

    return gui_exit_code;
}

int StartGridcoinQt(int argc, char *argv[], QApplication& app, OptionsModel& optionsModel,
                    interfaces::Node& gui_node, interfaces::Init* interface_init,
                    const GuiIpcInfo& ipc_info, GuiFrontEnd& frontend, bool& core_started,
                    bool& startup_messages_read)
{
    // Set global boolean to indicate intended presence of GUI to core.
    fQtActive = true;

    std::shared_ptr<ThreadHandler> threads = std::make_shared<ThreadHandler>();

    // Install qDebug() message handler to route to debug.log
    qInstallMessageHandler(DebugMessageHandler);

    // Subscribe to global signals from core
    uiInterface.ThreadSafeMessageBox_connect(ThreadSafeMessageBox);
    uiInterface.InitMessage_connect(InitMessage);
    uiInterface.Translate_connect(Translate);

    // Core-initiated shutdown (RPC stop / SIGTERM / low-disk abort) -> quit the
    // GUI, via the node interface's QueueShutdown bridge. gui_node is deliberately
    // the LOCAL node (GuiMain()'s local_init), NOT the remote one: in the split
    // build the GUI quits on the socket disconnect (#3227), and delivering the
    // daemon's shutdown over IPC would be the descoped core->GUI
    // "shutdown-imminent" push.
    // So in the monolith this fires on real core shutdown; in the split build it is
    // dormant (the local node's QueueShutdown never fires) and the disconnect hook
    // drives the quit. The returned Handler is kept only to keep the subscription
    // alive (RAII) for this function's scope; gui_node outlives this call.
    [[maybe_unused]] std::unique_ptr<interfaces::Handler> shutdown_handler =
        gui_node.handleInitShutdown(QueueShutdown);

    uiInterface.UpdateMessageBox_connect(UpdateMessageBox);

    // Custom splash (a normal top-level QWidget, not a QSplashScreen) so the
    // block-loading progress stays on top under Xwayland, where the
    // Qt::SplashScreen window type is dropped behind the other windows -- see
    // qt/splashscreen.h.
    // The splash lives for this whole function. splashref is cleared before the
    // splash is destroyed, so the static never dangles.
    struct SplashScope {
        GuiFrontEnd& fe;
        ~SplashScope() { splashref = nullptr; fe.destroySplash(); }
    } splash_scope{frontend};
    if (gArgs.GetBoolArg("-splash", true) && !gArgs.GetBoolArg("-min"))
    {
        splashref = frontend.createSplash();
    }

    app.processEvents();

    app.setQuitOnLastWindowClosed(false);

    // What this returns, and GuiMain with it.
    int exit_code = EXIT_SUCCESS;

    try
    {
        guiref = frontend.construct();
        // The main window dies at the end of this try block, including on
        // unwind. guiref is cleared before the window is destroyed, so the
        // static never dangles.
        struct MainWindowScope {
            GuiFrontEnd& fe;
            ~MainWindowScope() { guiref = nullptr; fe.destroyMain(); }
        } main_window_scope{frontend};

        GUILogPrintf("Starting Gridcoin");

        // Process topology (doc/multiprocess_design.md). The monolithic build
        // runs core init in this process (ThreadAppInit2 -> AppInit2) and wraps
        // the in-process core with a local Init. The multiprocess build
        // (-multiprocess) runs no core here: it connects to a separately-started
        // gridcoinresearchd, which runs the core and serves the interfaces over
        // IPC, and drives the models through that remote Init.
        const bool multiprocess = gArgs.GetBoolArg("-multiprocess", false);

        // The About dialog's multiprocess section (active only in the split
        // build) and the core's file paths for the debug log and config buttons,
        // which both builds have.
        frontend.setIpcConnectionInfo(ipc_info);

        if (multiprocess)
        {
            // The connect + GUI-side identity binding already ran in GuiMain() (so
            // OptionsModel could be built from the remote node's Init, which is
            // `interface_init` here). What remains needs the main window / event
            // loop: surface the mixed-build banner (empty commit strings = nothing
            // to warn about, or -nobuildwarn), and start the GUI's own log-archive
            // timer.
            if (ipc_info.git_commit_mismatch)
            {
                frontend.showBuildMismatchWarning(ipc_info.gui_version, ipc_info.node_version);
            }

            // The multiprocess GUI logs to its own file (set up in GuiMain() before
            // this function) but, unlike the node, runs no core scheduler to rotate
            // it. Drive the same daily-archive check the node schedules in
            // GRC::ScheduleBackgroundJobs: every 5 minutes archive(false) is a cheap
            // no-op until the day boundary is crossed (and a full no-op when
            // -logarchivedaily=false). Run it OFF the Qt main thread: when it does
            // archive, archive()'s gzip compression is synchronous and would freeze
            // the UI (the node runs archive() on its scheduler thread for the same
            // reason). archive() serializes on the logger mutex, so it is safe
            // off-thread; a guard skips a tick while a previous (slow) archive is
            // still compressing. The GUI owns this file exclusively, so the
            // close-rename-reopen is safe on every platform. Timer parented to
            // `app`, so it lives for the run.
            QTimer* logArchiveTimer = new QTimer(&app);
            QObject::connect(logArchiveTimer, &QTimer::timeout, [] {
                bool expected = false;
                if (!g_gui_archive_running.compare_exchange_strong(expected, true)) {
                    return;  // a previous archive pass is still running
                }
                try {
                    // Reap the previous pass before reusing the handle. The gate
                    // above proves it has finished its work, but its std::thread
                    // may not have exited yet -- and assigning over a joinable
                    // std::thread calls std::terminate. This join is therefore
                    // effectively free (it is not the 5-minute-old archive being
                    // waited on, only the last few instructions of its thread).
                    JoinGuiArchiveThread();
                    g_gui_archive_thread = std::thread([] {
                        RenameThread("gui-log-archive");
                        try {
                            fs::path plogfile_out;
                            LogInstance().archive(false, plogfile_out);
                        } catch (const std::exception& e) {
                            // A throw here would terminate the thread (and the
                            // process); contain it. The logger is left valid (the file is
                            // reopened before the cleanup step); the next tick retries.
                            GUILogPrintf("WARNING: GUI log archive pass failed: %s", AsciiWhat(e));
                        }
                        g_gui_archive_running = false;
                    });
                } catch (const std::exception& e) {
                    // std::thread construction can throw (e.g. resource exhaustion).
                    // Reset the guard so a later tick can retry, and don't let it
                    // escape the Qt slot (which would abort the GUI).
                    GUILogPrintf("WARNING: could not start GUI log archive thread: %s", AsciiWhat(e));
                    g_gui_archive_running = false;
                }
            });
            logArchiveTimer->start(300000);  // 5 minutes, matching the node's schedule
        }
        else
        {
            // Monolithic build: run core init in this process. interface_init (the
            // local Init created in GuiMain()) is already set; just start the init
            // thread. The readiness wait below polls interface_init->isCoreReady().
            if (!threads->createThread(ThreadAppInit2,threads,"AppInit2 Thread"))
            {
                GUILogPrintf("Error; NewThread(ThreadAppInit2) failed");
                return EXIT_FAILURE;
            }
        }

        {
             //10-31-2015
            while (!interface_init->isCoreReady())
            {
                app.processEvents();

                // The sleep here has to be pretty short to avoid a buffer overflow crash with
                // fast CPUs due to too many events. It originally was set to 300 ms and has
                // been reduced to 100 ms.
                UninterruptibleSleep(std::chrono::milliseconds{100});
            }

            if (splashref)
                frontend.finishSplash();

            // A start that failed has requested the shutdown before the core counts as ready.
            core_started = !ShutdownRequested();

            if (core_started) {
                // Put this in a block, so that the Model objects are cleaned up
                // before calling Shutdown(). interface_init (created above, ahead
                // of the readiness wait) outlives every model constructed here.
                std::unique_ptr<interfaces::Node> node = interface_init->makeNode();
                // The core's pushed chain and staking state. The core starts the cache
                // before this point; if it is not running, the GUI keeps the state it
                // shows at startup (no snapshot ever arrives) rather than crash.
                std::unique_ptr<interfaces::GuiState> gui_state = interface_init->makeGuiState();
                if (!gui_state) {
                    GUILogPrintf("WARNING: the core's GUI state cache is not running; the GUI will not "
                                 "show chain or staking state.");
                    gui_state = std::make_unique<NoGuiState>();
                }
                // Wallet startup completed above, so pwalletMain is set and
                // the monolithic Init must hand out a wallet interface. If
                // that invariant is ever broken, fail loudly instead of
                // dereferencing null below (assert alone compiles out under
                // NDEBUG).
                //
                // Shared with the front end, whose passphrase checks and wallet
                // backup run on the modal worker and may still be running when it
                // detaches.
                std::shared_ptr<interfaces::Wallet> wallet = interface_init->makeWallet();
                if (!wallet) {
                    // Throw rather than return: the enclosing catch funnels
                    // through handleRunawayException, and the normal
                    // Shutdown()/thread-teardown path still runs.
                    throw std::runtime_error("wallet interface unavailable after init");
                }
                // The windowed tx-table source (its store, worker thread, and
                // producer subscriptions). Owned here so it outlives the
                // WalletModel that drives it and is torn down — worker joined,
                // producers severed — before Shutdown() destroys the wallet.
                std::shared_ptr<interfaces::WalletTxSource> wallet_tx_source =
                    interface_init->makeWalletTxSource();
                if (!wallet_tx_source) {
                    throw std::runtime_error("wallet tx source unavailable after init");
                }
                // The windowed coin-control source (#3183): same ownership and
                // teardown contract as the tx source. Construction is cheap —
                // the initial wallet scan runs lazily on the coin-load worker
                // (WalletModel) at first dialog open, and the store
                // stays warm (but silent) between dialog opens.
                std::shared_ptr<interfaces::WalletCoinSource> wallet_coin_source;
                const std::string synthetic_coins = gArgs.GetArg("-devsyntheticcoins", "");
                if (!synthetic_coins.empty()) {
                    // DEV HARNESS: the #3183 acceptance-gate substitution — the
                    // real store/views/queue over synthetic records at the
                    // requested scale (see interfaces/wallet_coin_source.h).
                    int32_t synth_total = 0;
                    int32_t synth_groups = 3;
                    const std::size_t colon = synthetic_coins.find(":");
                    // Locale-independent parse (lint-locale-dependence bars
                    // atoi); a malformed argument is a dev-side typo, so fail
                    // loudly rather than silently harnessing the wrong scale.
                    if (!ParseInt32(synthetic_coins.substr(0, colon), &synth_total)
                        || (colon != std::string::npos
                            && !ParseInt32(synthetic_coins.substr(colon + 1), &synth_groups))) {
                        throw std::runtime_error(
                            "-devsyntheticcoins expects integers: <n>[:<groups>]");
                    }
                    wallet_coin_source =
                        interfaces::MakeSyntheticCoinSource(synth_total, synth_groups);
                } else {
                    wallet_coin_source = interface_init->makeWalletCoinSource();
                }
                if (!wallet_coin_source) {
                    throw std::runtime_error("wallet coin source unavailable after init");
                }
                // The Manual Research Claim interface over the node's wallet
                // (Phase 1d-i). Owned here so it outlives the MRCModel that
                // drives it.
                std::unique_ptr<interfaces::MRC> mrc = interface_init->makeMRC();
                if (!mrc) {
                    throw std::runtime_error("MRC interface unavailable after init");
                }
                // The voting interface (Phase 1d-iii): the poll table over the
                // core result cache and poll/vote submission. Owned here so it
                // outlives the VotingModel that drives it.
                std::unique_ptr<interfaces::VotingManager> voting_manager = interface_init->makeVotingManager();
                if (!voting_manager) {
                    throw std::runtime_error("voting interface unavailable after init");
                }
                // The researcher/beacon interface (Phase 1d-iv) over the node's
                // wallet. Owned here so it outlives the ResearcherModel that drives
                // it (and the MRCModel/VotingModel that read researcher state).
                std::unique_ptr<interfaces::ResearcherContext> researcher_context =
                    interface_init->makeResearcherContext();
                if (!researcher_context) {
                    throw std::runtime_error("researcher interface unavailable after init");
                }
                // The PSGT pool + multisig-workbench interface (Phase 1d-v) over
                // the node's wallet. Owned here so it outlives the PSGTPoolPage /
                // PSGTPoolTableModel and MultisignPSGTDialog that use it; cleared
                // from them on teardown below before this is destroyed.
                std::unique_ptr<interfaces::PSGTPoolContext> psgt_pool_context =
                    interface_init->makePSGTPoolContext();
                if (!psgt_pool_context) {
                    throw std::runtime_error("PSGT pool interface unavailable after init");
                }

                ClientModel clientModel(*node, *gui_state, &optionsModel);
                WalletModel walletModel(*wallet, *wallet_tx_source, *wallet_coin_source,
                                        &optionsModel);
                // Balances come from the state the core pushes.
                walletModel.setGuiState(clientModel.guiState());
                ResearcherModel researcherModel(*researcher_context, *gui_state, *clientModel.guiState());
                MRCModel mrcModel(*mrc, *gui_state, &walletModel, &clientModel, &researcherModel);
                VotingModel votingModel(*voting_manager, *researcher_context, clientModel, optionsModel, walletModel);

                // Thread the PSGT pool interface to the page + dialog before
                // setWalletModel() builds the page's table model (attachModels
                // keeps that order).
                const ModelBundle models{clientModel, walletModel, mrcModel, researcherModel, votingModel,
                                         *voting_manager, *researcher_context, psgt_pool_context.get(), wallet};

                // Declared before frontend_detach_guard, so it runs after the
                // detach on every path out of this block, and before Shutdown()
                // below destroys the wallet a check or a backup may still be using.
                const ModalWorkerDrainGuard modal_worker_drain_guard{
                    GuiIpcWorker::Current(GuiIpcWorker::Role::Modal), /*armed=*/!multiprocess};

                // Exception-safe teardown of the view models (Phase 1c-ii-c).
                // The main window lives in an OUTER scope than the models and
                // their sources, so on an exception thrown below (attachModels /
                // showMain / ipcInit / app.exec) the unwind would free the models
                // and sources FIRST and then destroy the window, whose view models
                // would unregister from an already-freed source (UAF). This guard
                // is declared AFTER the models and sources, so its destructor
                // runs BEFORE theirs on every exit path and detaches every model
                // while the sources are still alive. It is armed BEFORE
                // attachModels(), so it also covers a throw part-way through the
                // attach; the detach hooks tolerate a window whose models were
                // never or only partly attached. After the explicit
                // detachModels() on the normal path below it has nothing left to
                // run; if a hook throws inside that call, it resumes the detach at
                // the next hook. On any other throw path it is the only teardown.
                // After that detach its destructor also reaps the global
                // QThreadPool, so a pooled job started before the event loop
                // finishes while the models and sources above are still alive.
                FrontEndDetachGuard frontend_detach_guard{frontend};
                frontend.attachModels(models);

                // If -min option passed, start window minimized.
                frontend.showMain(gArgs.GetBoolArg("-min"));

                // Place this here as guiref has to be defined if we don't want to lose URIs
                ipcInit(argc, argv, ThreadSafeHandleURI);

#if defined(WIN32) && defined(QT_GUI)
                WinShutdownMonitor::registerShutdownBlockReason(QObject::tr("%1 didn't yet exit safely...").arg(QObject::tr(PACKAGE_NAME)), (HWND)frontend.nativeWindowId());
#endif

                GUILogPrintf("GUI loaded.");

                // Regenerate startup link, to fix links to old versions
                GUIUtil::SetStartOnSystemStartup(optionsModel.getStartAtStartup(), optionsModel.getStartMin());

                // Move the proxy and UPnP settings an earlier version kept in
                // Gridcoin-Qt.conf into the core, once. Changing them needs the
                // wallet passphrase, so this waits until the main window can ask
                // for it. A wallet that needs no passphrase is not asked, and
                // nothing is asked when there is nothing to move.
                const bool kept_for_the_run = optionsModel.legacyNetworkSettingsApplied();
                // The message's parent: the main window when the front end's is a
                // widget (BitcoinGUI), none otherwise.
                QWidget* const main_widget = qobject_cast<QWidget*>(guiref);
                optionsModel.migrateElevatedCoreSettings([main_widget, &walletModel, kept_for_the_run](const std::function<void()>& apply) {
                    const WalletModel::EncryptionStatus status = walletModel.getEncryptionStatus();
                    if (status == WalletModel::Locked || status == WalletModel::UnlockedForStakingOnly) {
                        QMessageBox::information(main_widget, PACKAGE_NAME, kept_for_the_run
                            ? QObject::tr("This version keeps the proxy and UPnP settings in the core. To keep "
                                          "the ones you set in an earlier version, enter your wallet passphrase. "
                                          "If you cancel, they are used for this session only, and you are asked "
                                          "again at the next start.")
                            : QObject::tr("This version keeps the proxy and UPnP settings in the core. To keep "
                                          "the ones you set in an earlier version, enter your wallet passphrase. "
                                          "If you cancel, they are discarded."));
                    }

                    WalletModel::UnlockContext ctx(walletModel.requestUnlock(CapabilityKind::Settings));
                    if (!ctx.isValid()) return false;

                    apply();
                    return true;
                });

#ifndef WIN32
                // In the split (-multiprocess) build the GUI runs no in-process
                // core, so it lacks init.cpp's SIGTERM/SIGINT handler. Install one
                // here so `kill`/the wallet control script can stop the GUI
                // gracefully while the systemd core keeps running. (Windows uses
                // WM_CLOSE via WinShutdownMonitor; the monolith uses the core's.)
                if (multiprocess) InstallGuiTerminationHandler(app);
#endif
                // The event loop and the teardown after it run inside
                // RunGuiEventLoop, which reaps the global QThreadPool before it
                // returns or lets an exception out. Pooled jobs started from the
                // event loop use objects declared above: the About dialog's
                // version check uses `node`, and PollTableModel's refresh uses
                // votingModel and, through it, voting_manager. On a throw, the
                // unwind destroys these locals before any catch clause runs, so
                // a join in the catch would come too late.
                RunGuiEventLoop([&] {
                    app.exec();

                    // Give SIGTERM/SIGINT their teeth back immediately. The notifier
                    // that consumed the self-pipe only runs inside the event loop, so
                    // from here on the installed handler would silently absorb both
                    // signals for the whole of teardown -- see RemoveGuiTerminationHandler.
                    RemoveGuiTerminationHandler();

                    // Stop the GUI-process-local URI-listener thread now that the
                    // event loop has returned (it no longer reads the core shutdown
                    // state; see qtipcserver ipcShutdown()).
                    ipcShutdown();

                    // Normal-path detach, in the established order: hide, then
                    // client, wallet, MRC, researcher, voting and PSGT, while every
                    // model and source in this block is still alive (the GuiFrontEnd
                    // detach hooks say why each must precede its model's
                    // destruction). frontend_detach_guard above enforces the same on
                    // the exception path. After this call the guard has nothing left
                    // to run; if a hook throws here, the guard resumes at the next
                    // hook as the exception unwinds.
                    frontend.detachModels();
                    guiref = nullptr;
                });

                // Drain any still-running pooled worker BEFORE the interfaces built
                // from this connection are destroyed. The About dialog's version
                // check runs on the global QThreadPool and dereferences
                // interfaces::Node; it is deliberately NOT joined when that dialog
                // closes (that would freeze the GUI thread for the libcurl timeout on
                // an ordinary close -- see ~AboutDialog), so it has to be reaped
                // before this block closes.
                //
                // MUST be inside this block: `node` and the other interfaces are
                // declared here and destroyed at the closing brace below, so waiting
                // after it would wait only AFTER the worker's Node is already gone --
                // which is the exact use-after-free this is here to prevent.
                // RunGuiEventLoop above returns only after it has waited for the pool's
                // tasks, so on this normal path the call finds none. A throw from the
                // event loop or the teardown never reaches this line; RunGuiEventLoop
                // waits on that path too.
                //
                // Not waitForDone(): it also ends the pool's threads, here, where the
                // connection may be open, or may have been dropped and still be
                // being destroyed on the loop thread. WaitForGlobalPoolTasks() waits
                // for the tasks alone. The pool's threads end in ~QCoreApplication,
                // after node_connection is gone (GuiMain() sets them never to expire).
                WaitForGlobalPoolTasks();
            }
            // Shut down the core and its threads (but don't exit Bitcoin-Qt
            // here). Only in the monolithic build: there the core runs in this
            // process. In the multiprocess build the core lives in the daemon
            // and manages its own lifetime; the GUI merely drops its connection
            // when GuiMain() unwinds after this returns (node_connection now lives
            // in GuiMain(), so it and the interfaces built from it outlive this
            // call).
            // A front end that queues the core's messages has shown those of a
            // failed start only in passing, so they stay until the user has read
            // them.
            startup_messages_read = WaitForStartupMessages(
                frontend, !core_started, multiprocess,
                [] {
                    GUILogPrintf("Main calling Shutdown...");
                    Shutdown(nullptr);
                },
                [&app] {
                    app.processEvents();
                    UninterruptibleSleep(std::chrono::milliseconds{100});
                },
                StopWasRequested);
        }

    }
    catch (const GuiFrontEndUnusable& e)
    {
        // The front end could not build its main window (a QML root that does
        // not load). construct() is the first call of the try block, so nothing
        // has started: in the monolithic build the core has not started, and
        // under -multiprocess only GuiMain's daemon connection is open. Report
        // it and end through the ordinary return below, so GuiMain unwinds and
        // closes that connection as on any other exit, instead of
        // handleRunawayException's exit(1).
        GUILogPrintf("Error: the GUI could not start: %s", AsciiWhat(e));
        tfm::format(std::cerr, "Error: the GUI could not start: %s\n", AsciiWhat(e));
        QMessageBox::critical(nullptr, PACKAGE_NAME,
                              QObject::tr("The GUI could not start:\n%1").arg(QString::fromStdString(AsciiWhat(e))));
        exit_code = EXIT_FAILURE;
    }
    catch (std::exception& e)
    {
        // Everything between the front end's `construct()` above and app.exec() -- and the
        // whole teardown block after exec() returns -- runs OUTSIDE
        // GridcoinApplication::notify(), so a node that vanishes there lands here
        // instead of on the silent-quit route. Apply the same test notify() does:
        // a lost daemon connection must never raise a modal (it would hang an
        // unattended or remote GUI forever) and must never take
        // handleRunawayException's exit(1), which skips unwinding while the capnp
        // loop thread is still live. Fall through to the ordinary return below
        // instead -- the same clean exit the on_disconnect path produces.
        // The `|| g_daemon_connection_lost` half is the same state-based backstop
        // as arm (b) in RouteGuiException() above, and carries the same
        // trade-off: once the connection is known lost, an unrelated exception
        // raised here is logged and swallowed rather than surfaced. See the long
        // comment at that arm for why surfacing is the worse option (modal on an
        // unattended front end; exit(1) without unwinding while the capnp loop
        // thread is live) and why matching on state is necessary at all
        // (libmultiprocess's raise text is not a stable contract).
        //
        // ONE DIFFERENCE WORTH KNOWING: this path falls through to the ordinary
        // return below, so the process exits EXIT_SUCCESS. That is intentional --
        // "the node this GUI was attached to went away" is a normal, expected end
        // to a multiprocess GUI session, not a failure of the GUI, and a supervisor
        // restarting on non-zero would flap. The consequence is that a real bug
        // caught by the state arm also exits 0; the WARN in the log is what
        // distinguishes the two, not the exit code.
        RemoveGuiTerminationHandler(); // no-op if exec() already did it
        if (IsDaemonDisconnectMessage(AsciiWhat(e)) || g_daemon_connection_lost.load()) {
            GUILogPrintf("IPC: the daemon connection was lost outside the GUI event loop "
                         "(startup or teardown): %s; exiting cleanly", std::string(AsciiWhat(e)));
            QuitOnDaemonConnectionLost("a GUI call outside the event loop was interrupted "
                                       "by the daemon disconnecting");
        } else {
            handleRunawayException(&e);
        }
    }
    catch (...)
    {
        RemoveGuiTerminationHandler();
        handleRunawayException(nullptr);
    }

    // delete thread handler
    threads->interruptAll();
    threads->removeAll();
    threads.reset();

    // Reap the GUI log-archive worker (multiprocess only). It is the one thread
    // this process starts that nothing else waits on, and returning from here
    // while it is mid close-rename-reopen would leave the log half-archived.
    JoinGuiArchiveThread();

    return exit_code;
}
