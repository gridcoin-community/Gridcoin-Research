// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2014-2025 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.


#include "chainparams.h"
#include "dbwrapper.h"
#include "gridcoin/support/block_finder.h"
#include "util.h"
#include "node/shutdown.h"
#include "util/threadnames.h"
#include "net.h"
#include "wallet/transfer_sources.h"
#include "wallet/walletdb.h"
#include <key_io.h>
#include "banman.h"
#include "base58.h"
#include "random.h"
#include "rpc/server.h"
#include "init.h"
#include "interfaces/gui_state.h"
#include "interfaces/handler.h"
#include "node/gui_cache.h"
#include "node/ui_interface.h"
#include "scheduler.h"
#include "validationinterface.h"
#include "script/interpreter.h"
#include "gridcoin/gridcoin.h"
#include "gridcoin/upgrade.h"
#include "gridcoin/backup.h"
#include "gridcoin/contract/registry.h"
#include "miner.h"
#include "net_processing.h"
#include "txmempool.h"
#include "node/blockstorage.h"
#include "node/access_policy.h"
#include "node/coherence.h"
#include "node/mempool_persist.h"
#include "node/psgt_pool.h"
#include "policy/fees.h"
#include <util/check.h>
#include <util/fsmodes.h>
#include <util/proc_hardening.h>
#include <util/sdnotify.h>
#include <util/strencodings.h>
#include <util/string.h>
#include <util/syserror.h>
#include <util/winservice.h>
#include "consensus/consensus.h"  // MAX_BLOCK_SIZE_GEN

#include <openssl/crypto.h>

#include <cstdio>
#include <iostream>
#include <mutex>
#include <set>
#include <thread>

static boost::thread_group threadGroup;

//! The proof-of-stake miner thread. Launched from AppInit2 Step 12 and joined
//! in Shutdown() after StopNode(), before the block-file flush, so a block
//! staked during shutdown cannot land after the flush (issue #2865). Owned
//! here rather than by net.cpp's netThreads because it is a staking thread,
//! not a network thread (issue #2558 PR 0).
static std::thread g_stake_miner_thread;

extern void ThreadAppInit2(void* parg);

#ifndef WIN32
#include <signal.h>
#include <sys/stat.h>
#endif

using namespace std;
CWallet* pwalletMain;

// Node-lifecycle flags (moved from main.cpp, issue #3125 C9; declared in
// init.h).
bool fQtActive = false;
std::atomic<bool> bGridcoinCoreInitComplete{false};

extern bool fConfChange;
extern bool fEnforceCanonical;
extern unsigned int nDerivationMethodIndex;
extern unsigned int nMinerSleep;
extern bool fUseFastIndex;
// Dump addresses to banlist.dat every 5 minutes (300 s)
static constexpr int DUMP_BANS_INTERVAL = 300;

// RPC client default timeout.
extern constexpr int DEFAULT_WAIT_CLIENT_TIMEOUT = 0;


std::unique_ptr<BanMan> g_banman;
std::unique_ptr<CScheduler> g_scheduler;
std::atomic<CScheduler*> g_scheduler_handle{nullptr};

//! Keeps unbroadcast.dat in step with the unbroadcast set. Enabled once AppInit2
//! has reloaded the set, so an early AppInit2 failure (which still runs
//! Shutdown) cannot overwrite a good unbroadcast.dat with the empty pool of an
//! init that never loaded it. Never enabled under -persistmempool=0, or when an
//! unreadable unbroadcast.dat could not be moved aside.
static node::UnbroadcastPersister g_unbroadcast_persister;

//! The GUI state cache's triggers (AppInit2 Step 13): each only marks the parts
//! its signal changes. Disconnected at the top of Shutdown(), with the cache.
static std::vector<std::unique_ptr<interfaces::Handler>> g_gui_cache_handlers;

namespace {
//! Bridges the validation-signal layer to the legacy ui_interface block
//! notification. Routing GUI tip updates through CValidationInterface (issue
//! #3030, workstream B3) keeps the Qt models subscribing to
//! uiInterface.NotifyBlocksChanged unchanged while letting any future
//! subscriber (e.g. a PeerManager) hook UpdatedBlockTip as well.
class UINotificationBridge : public CValidationInterface
{
protected:
    void UpdatedBlockTip(const CBlockIndex* pindexNew, const CBlockIndex* /*pindexFork*/, bool fInitialDownload) override
    {
        if (pindexNew == nullptr) return;
        uiInterface.NotifyBlocksChanged(fInitialDownload, pindexNew->nHeight,
                                        pindexNew->GetBlockTime(), pindexNew->nBits);
    }
};
UINotificationBridge g_ui_notification_bridge;
} // namespace

/**
 * The PID file facilities.
 */
static const char* GRIDCOIN_PID_FILENAME = "gridcoinresearchd.pid";

//! The options SetupUIArgs registers for the GUI process. The node registers them as hidden arguments only so that
//! one config file or command line can serve both programs without the node warning about, or rejecting, an option
//! it does not use. They are never node settings, and ChangeSettings refuses to store them.
static const std::vector<std::string> GUI_ONLY_ARGS{
    "-autotrustidentity", "-choosedatadir", "-devsyntheticcoins", "-guilogfile", "-ipcserviceuser", "-lang", "-min",
    "-nobuildwarn", "-resetguisettings", "-splash", "-style", "-suppressnetworkgraph"};

const std::vector<std::string>& GuiOnlyArgs()
{
    return GUI_ONLY_ARGS;
}

//! The config keys IgnoreGuiOnlyConfigArgs has already reported in this process.
static Mutex g_reported_gui_only_mutex;
static std::set<std::string> g_reported_gui_only GUARDED_BY(g_reported_gui_only_mutex);

std::vector<std::string> IgnoreGuiOnlyConfigArgs(ArgsManager& args)
{
    std::set<std::string> removed;

    args.LockSettings([&](util::Settings& settings) {
        for (auto& section : settings.ro_config) {
            for (const std::string& name : GuiOnlyArgs()) {
                // Keys in the read-only config layer have no leading '-'.
                if (section.second.erase(name.substr(1)) > 0) removed.insert(name);
            }
            if (section.second.erase("ipclogtrace") > 0) removed.insert("-ipclogtrace");
        }
    });

    // The caller may run this after each read of the config files; each key is reported once per process.
    LOCK(g_reported_gui_only_mutex);

    for (const std::string& name : removed) {
        if (!g_reported_gui_only.insert(name).second) continue;
        LogPrintf("ignored %s from the config file: in multiprocess mode GUI options come from the command line or "
                  "the GUI settings\n", name);
    }

    return std::vector<std::string>(removed.begin(), removed.end());
}

std::optional<std::string> MultiprocessGuiArgError(const ArgsManager& args)
{
    if (args.IsArgSet("-resetblockchaindata")) {
        return std::string("-resetblockchaindata is not available in the multiprocess GUI. "
                           "Stop the core and run gridcoinresearchd -resetblockchaindata.");
    }

    return std::nullopt;
}

static fs::path GetPidFile(const ArgsManager& args)
{
    return AbsPathForConfigVal(fs::path(args.GetArg("-pid", GRIDCOIN_PID_FILENAME)));
}

[[nodiscard]] static bool CreatePidFile(const ArgsManager& args)
{
    fsbridge::ofstream file{GetPidFile(args)};
    if (file) {
#ifdef WIN32
        tfm::format(file, "%d\n", GetCurrentProcessId());
#else
        tfm::format(file, "%d\n", getpid());
#endif
        return true;
    } else {
        return InitError(strprintf(_("Unable to create the PID file '%s': %s"), GetPidFile(args).string(), SysErrorString(errno)));
    }
}

//////////////////////////////////////////////////////////////////////////////
//
// Shutdown
//

#if HAVE_SYSTEM
static void ShutdownNotify(const ArgsManager& args)
{
    std::vector<std::thread> threads;
    for (const auto& cmd : args.GetArgs("-shutdownnotify")) {
        threads.emplace_back(runCommand, cmd);
    }
    for (auto& t : threads) {
        t.join();
    }
}
#endif

void StartShutdown()
{
    LogPrintf("Calling start shutdown...");

    // Set the request flag in every build. Init's stages and the GUI's startup read it, and
    // the daemon's main loop then calls Shutdown().
    SetShutdownRequested();

    // In the GUI, also leave the Qt main loop for a clean exit (Shutdown() is called in
    // bitcoin.cpp afterwards). The posted quit alone does not carry a stop that arrives while
    // the GUI starts. The GUI's startup wait runs posted events, and in no Qt version does a
    // quit run before exec() starts end the exec() that follows.
    if (fQtActive) uiInterface.QueueShutdown();
}

void Shutdown(void* parg)
{
    static CCriticalSection cs_Shutdown;
    static bool fTaken;

    // Make this thread recognisable as the shutdown thread
    RenameThread("grc-shutoff");

    bool fFirstThread = false;
    {
        TRY_LOCK(cs_Shutdown, lockShutdown);
        if (lockShutdown)
        {
            fFirstThread = !fTaken;
            fTaken = true;
        }
    }
    static bool fExit;
    if (fFirstThread)
    {
         LogPrintf("gridcoinresearch exiting...");

        #if HAVE_SYSTEM
            ShutdownNotify(gArgs);
        #endif

        SetShutdownInProgress();

        // Stop the GUI state cache before anything it reads goes: its timer takes
        // cs_main and reads the chain and the wallet. Disconnect its triggers,
        // unpublish it so SetBestChain stops updating it, and join the timer, not
        // under cs_main, which the timer may be waiting for. A no-op after an
        // early AppInit2 failure that never started it.
        LogPrintf("INFO: %s: Stopping the GUI state cache.", __func__);
        g_gui_cache_handlers.clear();
        node::StopGuiCache();

        // Signal to the scheduler to stop. Guarded because Shutdown() can run
        // after an early AppInit2 failure, before the scheduler is constructed.
        LogPrintf("INFO: %s: Stopping the scheduler.", __func__);

        // Unpublish BEFORE stopping, so a thread that is still running -- the
        // RPC workers are not stopped until much later -- sees "no scheduler"
        // rather than one that is about to stop servicing its queue.
        g_scheduler_handle.store(nullptr, std::memory_order_release);

        if (g_scheduler) g_scheduler->stop();

        // clean up any remaining threads running serviceQueue:
        LogPrintf("INFO: %s: Cleaning up any remaining threads in scheduler.", __func__);
        threadGroup.interrupt_all();
        threadGroup.join_all();

        LogPrintf("INFO: %s: Flushing wallet database.", __func__);
        bitdb.Flush(false);

        // Interrupt all sleeping threads.
        LogPrintf("INFO: %s: Interrupting sleeping threads.", __func__);
        g_thread_interrupt();

        LogPrintf("INFO: %s: Stopping net (node) threads.", __func__);
        StopNode();

        // The stake miner exits via ShutdownInProgress() plus the
        // g_thread_interrupt() call above, which wakes its MilliSleep.
        LogPrintf("INFO: %s: Stopping the stake miner thread.", __func__);
        if (g_stake_miner_thread.joinable()) {
            g_stake_miner_thread.join();
        }

        // Before the wallet database is closed below: a call still running in an
        // RPC worker can write to the wallet, which would open it again.
        LogPrintf("INFO: %s: Stopping RPC threads.", __func__);
        StopRPCThreads();

        // Drain any remaining background validation-interface callbacks on this
        // thread, then destroy the signals. Nothing holds the signals during a
        // call, so every thread that can raise one must be stopped first: the
        // scheduler, the net threads (ThreadMessageHandler accepts transactions
        // and blocks), the stake miner and the RPC workers, all joined above.
        // See issue #3649. A call from a multiprocess GUI has finished too: the
        // daemon destroys its IPC server, which waits for running calls, before
        // it calls Shutdown().
        LogPrintf("INFO: %s: Flushing background validation callbacks.", __func__);
        GetMainSignals().FlushBackgroundCallbacks();
        GetMainSignals().UnregisterBackgroundSignalScheduler();

        // Coordinate block-file and block-index DB state before exit so a
        // clean shutdown never leaves the LevelDB index referencing flat-file
        // data that hasn't been fsynced. The fsync on the active blk*.dat
        // covers the IBD case where the last block was written between
        // 5000-block fsync boundaries; the CTxDB::Sync() barrier then forces
        // the LevelDB WAL to disk so any pending CDiskBlockIndex entries are
        // durable. See issue #2865.
        //
        // This must run after StopNode() and the stake-miner join so that
        // every thread that can write a block (ThreadMessageHandler,
        // ThreadStakeMiner, ThreadScraper, and the rest of the net/peer
        // thread group) has been joined. Running it earlier leaves a small
        // race window where a block accepted during shutdown could land
        // after our flush and bypass the coordination guarantee Phase 2's
        // startup recovery relies on.
        LogPrintf("INFO: %s: Flushing block files and index DB.", __func__);
        {
            LOCK(cs_main);
            unsigned int nFile = 0;
            bool block_file_synced = false;
            // Without a genesis block no block chain was loaded, and the block index holds no block
            // of this run, so there is nothing to flush. In a new data directory the index database
            // does not exist yet either, and the CTxDB below, which does not create one, would throw.
            if (!pindexGenesisBlock) {
                LogPrintf("INFO: %s: No block chain was loaded, so there is nothing to flush.", __func__);
            } else if (FILE* fp = AppendBlockFile(nFile)) {
                block_file_synced = FileCommit(fp);
                // The handle is cached and owned by blockstorage, not by us.
                CloseBlockFile();
                if (!block_file_synced) {
                    LogPrintf("WARN: %s: FileCommit failed for blk%04u.dat during shutdown; "
                              "skipping LevelDB sync barrier so the block-index DB does not "
                              "become durable referencing unflushed flat-file data.",
                              __func__, nFile);
                }
            } else {
                LogPrintf("WARN: %s: AppendBlockFile failed during shutdown; "
                          "skipping LevelDB sync barrier.", __func__);
            }
            if (block_file_synced) {
                if (!CTxDB().Sync()) {
                    LogPrintf("WARN: %s: CTxDB::Sync failed during shutdown.", __func__);
                }
            }
        }

        LogPrintf("INFO: %s: Final flush of wallet database and closing wallet database file.", __func__);
        bitdb.Flush(true);

        // Persist the unbroadcast set -- the node's own transactions that have not
        // yet been seen propagating -- so a restart does not silently drop them.
        // The scheduler kept the file current while the node ran, and is stopped;
        // this final write catches whatever changed since its last pass. It comes
        // after the RPC server stops, so a send or a cancelunbroadcasttransaction
        // that arrived during shutdown is in it. The whole pool is intentionally
        // NOT saved: every other tx is redelivered by block/inv gossip. A no-op
        // unless the reload in AppInit2 enabled the persister (see its
        // declaration).
        if (g_unbroadcast_persister.Write(mempool)) {
            LogPrintf("INFO: %s: Persisted the unbroadcast set.", __func__);
        }

        // Tear down the message processor and connection manager only AFTER the RPC
        // worker threads are stopped (issue #2558). RPC handlers
        // (getpeerinfo/getconnectioncount/disconnectnode/addnode) call into
        // g_connman/g_peerman, which now OWN the node list (m_nodes/m_nodes_mutex);
        // destroying them while an RPC call is in flight would lock a destroyed mutex
        // and read freed node storage -- a use-after-free. (When the list was a file
        // global with static lifetime this window was benign; the storage move makes
        // it dangerous, so the reset moves below StopRPCThreads.) The net threads that
        // drove the message processor were already joined by StopNode() above, and the
        // stake miner above too, so this is the first point at which no thread -- net,
        // RPC, or miner -- can still touch either. Reset the peer manager before the
        // connection manager it is associated with (PR 8a).
        //
        // Defensive/idiomatic unregister before destruction (issue #3125 C8; see
        // the comment on the Unregister block further below): in the current
        // teardown order this is a no-op -- UnregisterBackgroundSignalScheduler()
        // earlier in Shutdown() already disconnected every subscriber -- and the
        // operative safety invariant is the thread joins described above.
        if (g_peerman) UnregisterValidationInterface(g_peerman.get());
        if (g_peerman) g_peerman.reset();
        if (g_connman) g_connman.reset();

        // Then the ban manager, as upstream does. Its destructor writes the ban
        // list, which has to happen here, while the process is whole, and not
        // during static destruction after main() returns, when the RNG and other
        // state the write uses may already be gone. Nothing can reach it now:
        // the scheduler that dumps it periodically, the net threads and the RPC
        // workers are stopped above, and the peer manager that held a pointer to
        // it is gone. The node interface the GUI uses checks for a null g_banman.
        g_banman.reset();

        // This is necessary here to prevent a snapshot download from failing at the cleanup
        // step because of a write lock on accrual/registry.dat.
        GRC::CloseResearcherRegistryFile();

        fs::remove(GetPidFile(gArgs));
        // Defensive/idiomatic: a subscriber unregisters itself before deletion. In the
        // current teardown order these are no-ops -- GetMainSignals().UnregisterBackground-
        // SignalScheduler() earlier in Shutdown() already reset CMainSignals' internals and
        // disconnected every subscriber -- but keeping them makes the subscribers' lifetimes
        // self-contained and load-bearing again if that ordering is ever changed.
        UnregisterValidationInterface(&g_psgt_pool);
        UnregisterValidationInterface(&g_ui_notification_bridge);
        UnregisterValidationInterface(pwalletMain);
        delete pwalletMain;
        // Null the global so any late/defensive `if (pwalletMain)` guard (e.g. the
        // scheduled wallet-rebroadcast job) is load-bearing rather than seeing a
        // dangling pointer. Safe today only because the scheduler thread is already
        // joined above; nulling hardens against future teardown reordering.
        pwalletMain = nullptr;
        // close transaction database to prevent lock issue on restart
        // This causes issues on daemons where it tries to create a second
        // lock file.
        //CTxDB().Close();
        ECC_Stop();
        UninterruptibleSleep(std::chrono::milliseconds{50});
        LogPrintf("Gridcoin exited");
        fExit = true;
    }
    else
    {
        while (!fExit)
            UninterruptibleSleep(std::chrono::milliseconds{100});
    }
}

#ifndef WIN32
static void HandleSIGTERM(int)
{
    MarkStopRequested();
    SetShutdownRequested();
}

static void HandleSIGHUP(int)
{
    // Ask the logger to reopen debug.log on the next write (log rotation).
    // m_reopen_file is a std::atomic<bool>, and by the time any signal is
    // delivered LogInstance() just returns the already-constructed logger, so
    // this handler only flips an atomic flag -- the same reopen mechanism Bitcoin
    // Core uses from its SIGHUP handler. (This does not make the whole handler
    // formally async-signal-safe; it replaces the former fReopenDebugLog global,
    // which only shadowed this flag.)
    LogInstance().m_reopen_file = true;
}
#else
static BOOL WINAPI consoleCtrlHandler(DWORD dwCtrlType)
{
    // Windows sends a service CTRL_LOGOFF_EVENT whenever any user signs out. Handled, so that
    // nothing ends the process, and ignored: the service stops on the service manager's word.
    if (!util::winsvc::ConsoleEventStopsNode(dwCtrlType, util::winsvc::IsRunningAsWindowsService())) {
        return TRUE;
    }

    MarkStopRequested();
    SetShutdownRequested();
    Sleep(INFINITE);
    return true;
}
#endif


#ifndef WIN32
static void registerSignalHandler(int signal, void(*handler)(int))
{
    struct sigaction sa;
    sa.sa_handler = handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(signal, &sa, nullptr);
}
#endif

void RegisterShutdownSignalHandlers()
{
#ifndef WIN32
    registerSignalHandler(SIGTERM, HandleSIGTERM);
    registerSignalHandler(SIGINT, HandleSIGTERM);
#endif
}


bool static Bind(const CService &addr, bool fError = true) {
    if (IsLimited(addr))
        return false;
    std::string strError;
    if (!BindListenPort(addr, strError)) {
        if (fError)
            return InitError(strError);
        return false;
    }
    return true;
}

//! A random 256-bit RPC password, base58-encoded.
//!
//! Base58 is alphanumeric, which matters twice over: the config parser sees no
//! character it treats specially, and core rejects '#' in an rpcpassword outright
//! (a config line is cut at the first '#'). The encoding is 43-44
//! characters, so it can never collide with the fixed username either.
static std::string GenerateRpcPassword()
{
    unsigned char rand_pwd[32];
    GetRandBytes(rand_pwd);

    return EncodeBase58(rand_pwd);
}

//! Logs that the RPC credentials are not added to \p config_file, which is not this account's,
//! and what to do instead. On Windows it names the owner and the fixes: for the service, whose
//! file belongs to the administrators by design, adding the credentials by hand or rerunning
//! gridcoin-service.exe install --reconfigure, and otherwise also making the file this
//! account's (fsmodes::WinNotOwnedText).
static void LogNotAddingRpcCredentials(const fs::path& config_file)
{
#ifndef WIN32
    LogPrintf("AddMissingRpcCredentials: not adding RPC credentials to %s: it is not owned by this account; the "
              "package or the administrator provides them",
              config_file.string());
#else
    const bool service = util::winsvc::IsRunningAsWindowsService();
    LogPrintf("AddMissingRpcCredentials: not adding RPC credentials to %s: %s. %s", config_file.string(),
              fsmodes::WinNotOwnedText(config_file, service),
              service ? "Add rpcuser and rpcpassword to the file by hand, or rerun gridcoin-service.exe install "
                        "--reconfigure as an administrator"
                      : "Otherwise add rpcuser and rpcpassword to the file by hand");
#endif
}

namespace {
//! The start's check of the files of the data directory \p datadir (fsmodes::CheckOwnerOnlyModes):
//! the directory itself, the configuration and settings files, the wallet, the backup directory and
//! \p debuglog, as the arguments name them. Nothing is created or changed.
std::vector<fsmodes::ModeFinding> CheckDataDirFiles(const fs::path& datadir, const fs::path& debuglog)
{
    fs::path settings_path;
    if (!gArgs.GetSettingsPath(&settings_path, /* temp= */ false)) settings_path.clear();
    const fs::path wallet_file = datadir / gArgs.GetArg("-wallet", "wallet.dat");

    return fsmodes::CheckOwnerOnlyModes(datadir, GetConfigFile(), settings_path, wallet_file,
                                        GRC::GetBackupPath(), debuglog);
}
} // namespace

bool ReportDataDirPermissions(std::ostream& out)
{
    // The network's data directory as GetDataDir() resolves it, worked out first without that
    // call, which creates a directory that is missing.
    fs::path datadir;
    const std::string datadir_arg = gArgs.GetArg("-datadir", "");
    boost::system::error_code ec;
    if (datadir_arg.empty()) {
        datadir = GetDefaultDataDir();
    } else {
        datadir = fs::system_complete(datadir_arg, ec);
        if (ec) datadir = datadir_arg;
    }
    datadir /= BaseParams().DataDir();

    // status() sets ec for a path that does not exist too; its type tells that (file_not_found) from
    // a path it cannot read (status_error), such as one below a directory this account may not search.
    const fs::file_status status = fs::status(datadir, ec);
    if (!fs::is_directory(status)) {
        std::string state = " does not exist";
        if (status.type() == fs::file_type::status_error) {
            state = " cannot be read (" + ec.message() + ")";
        } else if (fs::exists(status)) {
            state = " is not a directory";
        }
        out << "The data directory " << datadir.string() << state << ", so nothing was checked.\n";
        return false;
    }

    // It is there, so neither GetDataDir() nor the paths below it create anything.
    const fs::path resolved = GetDataDir();
    if (resolved.empty()) {
        out << "The data directory " << datadir.string() << " cannot be used, so nothing was checked.\n";
        return false;
    }

    // debug.log where InitLogging puts it.
    const std::vector<fsmodes::ModeFinding> findings =
        CheckDataDirFiles(resolved, AbsPathForConfigVal(gArgs.GetArg("-debuglogfile", DEFAULT_DEBUGLOGFILE)));
    for (const fsmodes::ModeFinding& finding : findings) {
        out << finding.message;
        if (finding.message.empty() || finding.message.back() != '\n') out << '\n';
    }
    if (findings.empty()) {
        out << "No file checked in " << resolved.string() << " gives another account access.\n";
    }

    return findings.empty();
}

//! Add generated RPC credentials to an EXISTING configuration file that has none.
//!
//! CreateNewConfigFile only runs when there is no configuration file at all
//! (IsConfigFileEmpty is misnamed -- it reports that the file could not be opened,
//! not that it is empty). So generating credentials there fixes only a genuinely
//! fresh install. Two cases it does not reach, both of which end with a daemon that
//! will not run:
//!
//!  - Retrofit. An existing wallet's config was written by a build that emitted only
//!    addnode= lines. The monolithic GUI never needed RPC credentials, so nobody ever
//!    noticed. Point gridcoinresearchd at that same data directory -- which is exactly
//!    what moving an existing install to multiprocess does -- and it soft-sets -server,
//!    StartRPCThreads refuses the empty password, and the core exits during startup.
//!    Under a service manager that is a silent retry-fail at boot.
//!  - The newbie headless install. Someone hand-writes a config, forgets credentials,
//!    and ends up with an instance that cannot be controlled at all.
//!
//! The expectation for a headless daemon is that it answers RPC on loopback, so that
//! the local endpoint is controllable. No autounlock on Linux needs it: the core pulls
//! the stake-only passphrase from the helper over a socket (-autounlocksocket), and the
//! Windows scheduled task's autounlock reads its own file (-autounlockblob).
//!
//! Scope, deliberately narrow:
//!  - Only when an RPC server is actually being started. An explicit server=0 is a real
//!    choice and is honoured -- the config is not touched (the Windows Core-Stop task,
//!    which stops the core over RPC, then cannot).
//!  - Only into a file this account owns (fsmodes::OwnedByUs: owned by the effective user,
//!    and not a symbolic link; on Windows, owned by the process's token user, and not a
//!    reparse point). A conf owned by root, by the administrators or by another account --
//!    the different-account service, whose package or administrator writes the credentials
//!    -- is left alone, with one log line, and StartRPCThreads then names the file and
//!    what it needs (MissingRpcPasswordMessage).
//!  - Only ever APPENDS. Nothing already in the file is rewritten or removed. A missing
//!    rpcpassword is an absence rather than a decision -- no interface ever offered the
//!    user a way to choose it -- which is what separates this from the data directory
//!    ACL rule, where widening the permissions IS a deliberate act we must not undo.
//!  - Each key independently: a user who set rpcuser but no password keeps their name.
void AddMissingRpcCredentials()
{
    const bool need_user = gArgs.GetArg("-rpcuser", "").empty();
    const bool need_password = gArgs.GetArg("-rpcpassword", "").empty();

    if (!need_password && !need_user) return;

    const fs::path config_file = GetConfigFile();

    if (!fsmodes::OwnedByUs(config_file)) {
        LogNotAddingRpcCredentials(config_file);
        return;
    }

    // Warn rather than re-tighten. We are adding a secret to a file the operator already
    // owns, and this branch's rule is that permissions the user set are left as the user
    // set them -- the same choice ipc::Process::bind() makes for a pre-existing data
    // directory. Say so loudly instead, because a credential in a group-readable file is
    // worth acting on.
#ifndef WIN32
    struct stat st;
    if (::stat(config_file.string().c_str(), &st) == 0 && (st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        LogPrintf("WARNING: %s: %s is readable by other users (mode %03o) and is about to receive a "
                  "generated RPC password. Leaving the permissions as configured; chmod 600 it if that "
                  "is not what you want.",
                  __func__, config_file.string(), static_cast<unsigned>(st.st_mode & 07777));
    }
#endif

    // Lead with a newline: an existing file need not end with one, and silently gluing
    // rpcuser= onto the tail of somebody's last directive would corrupt their config.
    std::string credentials = "\n"
                              "# Generated because an RPC server is being started without credentials, which\n"
                              "# the daemon refuses to do. Without these it would not start at all. Change\n"
                              "# them if you like; do not leave rpcpassword empty or equal to rpcuser.\n";

    if (need_user) credentials += "rpcuser=gridcoinrpc\n";
    if (need_password) credentials += "rpcpassword=" + GenerateRpcPassword() + "\n";

    // The file is opened without following a link and checked again on the open descriptor
    // (on Windows, the handle), so one swapped for a link or for another account's file since
    // OwnedByUs() looked is not written.
    const fsmodes::AppendResult appended = fsmodes::AppendToOwnedFile(config_file, credentials);

    if (appended.status == fsmodes::AppendStatus::NotOwned) {
        LogNotAddingRpcCredentials(config_file);
        return;
    }
    if (appended.status == fsmodes::AppendStatus::OpenFailed) {
        // Not fatal here: fall through to StartRPCThreads, which already fails with a
        // clear message telling the operator exactly what to put in the file. This is
        // no worse than the behaviour before this function existed.
        LogPrintf("WARNING: %s: could not open %s to add the missing RPC credentials",
                  __func__, config_file.string());
        return;
    }
    if (appended.status == fsmodes::AppendStatus::WriteFailed) {
        LogPrintf("WARNING: %s: could not write the missing RPC credentials to %s: %s",
                  __func__, config_file.string(), appended.error);
        return;
    }

    // Re-read so THIS start works rather than only the next one -- the whole point is that
    // an unattended boot does not need a human. Same pattern as the fresh-config branch.
    std::string error_msg;

    if (!gArgs.ReadConfigFiles(error_msg, true)) {
        LogPrintf("WARNING: %s: added RPC credentials but could not re-read the configuration: %s",
                  __func__, error_msg);
        return;
    }

    LogPrintf("%s: added generated RPC credentials to %s (an RPC server was requested without them)",
              __func__, config_file.string());
}

//! Write the first-run configuration file, including RPC credentials. Returns whether it
//! created the file.
//!
//! The credentials are not optional garnish. gridcoinresearchd soft-sets
//! -server (gridcoinresearchd.cpp), so StartRPCThreads() runs on every daemon
//! start, and it refuses to start with an empty rpcpassword. Without credentials
//! here a genuinely fresh headless install cannot come up at all: the daemon
//! creates its data directory, writes this file, and then exits telling the
//! operator to put a password in the file it just wrote. That blocks exactly the
//! deployment the multiprocess split is built around -- the core started first by
//! a service manager (Windows scheduled task, systemd unit), where no GUI has run
//! and no human is present to edit a config mid-boot.
//!
//! The generated password is a random 256-bit value, base58-encoded, with a fixed
//! username that differs from it.
//! Nobody needs to memorise it -- it exists so the local RPC endpoint is not
//! open, and local RPC clients read it from this file.
//!
//! The file is created exclusively and owner-only from creation
//! (fsmodes::CreateNewOwnerOnlyFile): mode 0600 whatever the umask, or on Windows the
//! owner-only access list rather than the one it would inherit. A name that is taken, by a
//! file that could not be read or by a link, whether or not it leads anywhere, is left as
//! it is: nothing there is followed, truncated or written.
static bool CreateNewConfigFile()
{
    const fs::path config_file = GetConfigFile();

    std::string text = "# RPC credentials, generated on first run. The local RPC interface is\n"
                       "# credential-protected even though it listens on localhost only; the\n"
                       "# daemon will not start without them. Change them if you like, but do\n"
                       "# not leave rpcpassword empty or equal to rpcuser.\n"
                       "rpcuser=gridcoinrpc\n"
                       "rpcpassword=" + GenerateRpcPassword() + "\n";

    // Bootstrap peers for the public networks, and only for those.
    //
    // On testnet these are load-bearing rather than a convenience: ThreadDNSAddressSeed2
    // and the pnSeed fallback in ThreadOpenConnections2 are both mainnet-only, chainparams
    // carries no per-network seed list, and peers.dat is empty on a fresh node -- so
    // without these lines a fresh testnet node has no automatic peer discovery at all.
    // They are resolved against Params().GetDefaultPort(), so testnet dials them on its
    // own port rather than mainnet's. That is why the guard here is IsMockableChain()
    // and not OnMainnet(): excluding testnet would strand it.
    //
    // Regtest is a private, local chain, so writing real-network hostnames into its
    // config is wrong twice over -- an isolated test chain resolves and repeatedly dials
    // third-party production hosts, and the lines persist for the life of the datadir.
    //
    // The credentials above are still written on every network: the daemon soft-sets
    // -server and StartRPCThreads refuses to start without them.
    if (!Params().IsMockableChain()) {
        text += "\n"
                "addnode=addnode-us-central.cycy.me\n"
                "addnode=ec2-3-81-39-58.compute-1.amazonaws.com\n"
                "addnode=gridcoin.network\n"
                "addnode=seeds.gridcoin.ifoggz-network.xyz\n"
                "addnode=seed.gridcoin.pl\n"
                "addnode=www.grcpool.com\n";
    }

    bool taken = false;
    std::optional<std::string> not_owner_only;
    std::string error;
    std::FILE* const file = fsmodes::CreateNewOwnerOnlyFile(config_file, taken, not_owner_only, error);

    if (file == nullptr) {
        if (taken) {
            LogPrintf("WARNING: %s: not creating the configuration file %s: the name is taken, by a link or by a "
                      "file this process cannot read, and nothing there is written over",
                      __func__, config_file.string());
        } else {
            LogPrintf("WARNING: %s: could not create the configuration file %s: %s", __func__, config_file.string(),
                      error);
        }
        return false;
    }

    if (not_owner_only) {
        LogPrintf("WARNING: %s: %s is not owner-only (%s); it holds the generated RPC password", __func__,
                  config_file.string(), *not_owner_only);
    }

    const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    const bool closed = std::fclose(file) == 0;

    if (!written || !closed) {
        // The file was created above, so removing it takes nothing of anyone's, and the next
        // start creates it again.
        boost::system::error_code ec;
        fs::remove(config_file, ec);
        LogPrintf("WARNING: %s: could not write the configuration file %s", __func__, config_file.string());
        return false;
    }

    return true;
}

bool PrepareConfigFile(std::string& error)
{
    error.clear();

    if (IsConfigFileEmpty())
    {
        // The service's configuration file is gridcoin-service.exe's, owned by the
        // administrators. The service never writes one of its own.
        if (util::winsvc::IsRunningAsWindowsService()) {
            error = strprintf("The configuration file %s does not exist or cannot be read. %s",
                              GetConfigFile().string(), util::winsvc::SERVICE_CONF_SETUP);
            return false;
        }

        if (CreateNewConfigFile()) {
            std::string error_msg;

            if (!gArgs.ReadConfigFiles(error_msg, true)) {
                LogPrintf("WARNING: %s: created %s but could not read it: %s", __func__, GetConfigFile().string(),
                          error_msg);
            }
        }
    } else {
        if (!GRC::CleanConfig()) {
            InitWarning("Failed to clean obsolete config keys.");
        }

        // An existing config predating first-run credential generation, or a hand-written
        // one, otherwise leaves a daemon that cannot start. Only when an RPC server is
        // actually being started; -server is soft-set by gridcoinresearchd before AppInit2
        // runs, so it is already known here, and an explicit server=0 is honoured.
        if (gArgs.GetBoolArg("-server", false)) {
            AddMissingRpcCredentials();
        }
    }

    return true;
}

void AddLoggingArgs(ArgsManager& argsman)
{
    argsman.AddArg("-debuglogfile=<file>", strprintf("Specify location of debug log file. Relative paths will be prefixed "
                                                     "by a net-specific datadir location. (-nodebuglogfile to disable; "
                                                     "default: %s)",
                                                     DEFAULT_DEBUGLOGFILE),
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-debug=<category>", "Output debugging information (default: -nodebug, supplying <category> is optional). "
                                        "If <category> is not supplied or if <category> = 1, output all debugging information. <category> can be: "
                   + ListLogCategories() + ". This option can be specified multiple times to output multiple categories.",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-debugexclude=<category>", strprintf("Exclude debugging information for a category. Can be used in"
                                                         " conjunction with -debug=1 to output debug logs for all categories"
                                                         " except the specified category. This option can be specified"
                                                         " multiple times to exclude multiple categories."),
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-logtimestamps", strprintf("Prepend debug output with timestamp (default: %u)", DEFAULT_LOGTIMESTAMPS),
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-logthreadnames", strprintf("Prepend debug output with name of the originating thread (default: %u)", DEFAULT_LOGTHREADNAMES),
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-logtimemicros", strprintf("Add microsecond precision to debug timestamps (default: %u)",
                                               DEFAULT_LOGTIMEMICROS),
                   ArgsManager::ALLOW_ANY | ArgsManager::DEBUG_ONLY | ArgsManager::SETTING_FREE,
                   OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-logips", strprintf("Include IP addresses in debug output (default: %u)", DEFAULT_LOGIPS),
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-printtoconsole", "Send trace/debug info to console (default: 0) )",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-printtodebugger", "Send trace/debug info to debugger (default: 0)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-shrinkdebugfile", "Shrink debug.log file on client startup (default: 1 when no -debug)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-logarchivedaily", "Archive log file to compressed archive daily (default: 1)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-deleteoldlogarchives", "Delete oldest log archive files in excess of -logarchiveretainnumfiles "
                                            "setting",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-logarchiveretainnumfiles=<num>", "Specify number of compressed log archive files to retain"
                                                      " (default: 30)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-org=<string>", "Set organization name for identification (default: not set). Required for use "
                                    "on testnet. Do not set this for a wallet on mainnet.",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::DEBUG_TEST);
}

void SetupServerArgs()
{
    ArgsManager& argsman = gArgs;

    SetupHelpOptions(argsman);
    argsman.AddArg("-help-debug", "Print help message with debugging options and exit",
                   ArgsManager::ALLOW_ANY, OptionsCategory::DEBUG_TEST);

    AddLoggingArgs(argsman);

    const auto defaultBaseParams = CreateBaseChainParams(CBaseChainParams::MAIN);
    const auto testnetBaseParams = CreateBaseChainParams(CBaseChainParams::TESTNET);
    const auto defaultChainParams = CreateChainParams(CBaseChainParams::MAIN);
    const auto testnetChainParams = CreateChainParams(CBaseChainParams::TESTNET);

    // Hidden Options
    std::vector<std::string> hidden_args = {"-dbcrashratio", "-forcecompactdb", "-fastindex"};
    // The GUI's own options; SetupUIArgs registers them properly for the GUI.
    hidden_args.insert(hidden_args.end(), GUI_ONLY_ARGS.begin(), GUI_ONLY_ARGS.end());

    // Listed Options
    // General
    argsman.AddArg("-version", "Print version and exit", ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-reportpermissions", "Report the files of the data directory whose permissions give other "
                   "accounts access, each with the command that removes that access, and exit: 0 when there is "
                   "none, 1 otherwise. Reads only the command line (-datadir, -testnet, -conf, -wallet, "
                   "-backupdir, -debuglogfile, -settings), starts no node, and creates and changes nothing. "
                   "Command line only.",
                   ArgsManager::ALLOW_BOOL | ArgsManager::COMMAND_LINE_ONLY, OptionsCategory::OPTIONS);
    // TODO: Read-only config file?
    argsman.AddArg("-conf=<file>", strprintf("Specify path to read-only configuration file. Relative paths will be prefixed"
                                             " by datadir location. (default: %s)", GRIDCOIN_CONF_FILENAME),
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-pid=<file>", strprintf("Specify pid file. Relative paths will be prefixed by a net-specific datadir"
                                            " location. (default: %s)", GRIDCOIN_PID_FILENAME),
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-datadir=<dir>", "Specify data directory", ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-blocksdir=<dir>", "Specify directory to hold block data (default: <datadir>)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-nonewprivs", strprintf("On Linux, set NO_NEW_PRIVS and drop the capability bounding set at "
                                            "startup so the daemon and its children can never gain privileges "
                                            "(e.g. via a setuid binary). Best-effort defence-in-depth; ignored on "
                                            "other platforms (default: %u)", DEFAULT_NO_NEW_PRIVS),
                   ArgsManager::ALLOW_BOOL, OptionsCategory::OPTIONS);
    argsman.AddArg("-debugallowtracer", "Developers only: start under a debugger or tracer and leave the process "
                   "dumpable so the debugger can read it. Never use with a wallet you care about.",
                   ArgsManager::ALLOW_BOOL | ArgsManager::DEBUG_ONLY | ArgsManager::COMMAND_LINE_ONLY,
                   OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-wallet=<dir>", "Specify wallet file (within data directory)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-dbcache=<n>", strprintf("Set database cache size in megabytes (%d to %d, default: %d)",
                                             nMinDbCache, nMaxDbCache, nDefaultDbCache),
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
    argsman.AddArg("-txindexdbcache=<n>", strprintf("Set txindex (leveldb) database cache size in megabytes "
                                                    "(%d to %d, default: %d)",
                                                    nMinDbCache, nMaxTxIndexCache, nDefaultDbCache),
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
    argsman.AddArg("-dblogsize=<n>", "Set database disk log size in megabytes (default: 100)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
    argsman.AddArg("-synctime", "Sync time with other nodes (default: 1). Disabling this is strongly discouraged, even if"
                                " this computer syncs with NTP: with -synctime=0 this node uses only its own clock, does"
                                " not correct an error in it, and while it stakes shows a warning that it has no network"
                                " time quorum.",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
    argsman.AddArg("-paytxfee=<amt>", "Fee per KB to add to transactions you send",
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-mintxfee=<amt>", "Minimum fee rate, per KB, a transaction must pay to be included in a block this node stakes (default: 0.001 GRC). Does not affect transactions you send; use -paytxfee for that.",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
    argsman.AddArg("-mininput=<amt>", "When creating transactions, ignore inputs with value less than this (default: 0.01)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
    argsman.AddArg("-testnet", "Use the test network", ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
#if HAVE_SYSTEM
    argsman.AddArg("-blocknotify=<cmd>", "Execute command when the best block changes (%s in cmd is replaced by block hash)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SENSITIVE, OptionsCategory::OPTIONS);
    argsman.AddArg("-walletnotify=<cmd>", "Execute command when a wallet transaction changes (%s in cmd is replaced by TxID)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SENSITIVE, OptionsCategory::OPTIONS);
    argsman.AddArg("-projectnotify=<cmd>", "Execute command when a project is added to or removed from the whitelist, or "
                                           "an existing project's status changes",
                   ArgsManager::ALLOW_ANY | ArgsManager::SENSITIVE, OptionsCategory::OPTIONS);
    argsman.AddArg("-pollnotify=<cmd>", "Execute command when a poll is added/deleted/expiring (%s1 in cmd is replaced by poll id,"
                                        "%s2 is replaced by status: added, deleted, expiration warning)",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT | ArgsManager::SENSITIVE,
                   OptionsCategory::OPTIONS);
    argsman.AddArg("-pollexpirewarningtime=<hours>", "Hours before poll expiration to execute notification command. Default is "
                                                     "7 days (168 hours)",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT | ArgsManager::SETTING_FREE,
                   OptionsCategory::OPTIONS);
    argsman.AddArg("-psgtnotify=<cmd>", "Execute command when the PSGT pool changes (%s1 in cmd is replaced by the multisig "
                                        "image hash, %s2 by the event: added, updated, expired, completed, "
                                        "conflict-mempool, conflict-block, removed; %s3 by the unsigned transaction id)",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT | ArgsManager::SENSITIVE,
                   OptionsCategory::OPTIONS);
#endif
    argsman.AddArg("-confchange", "Require confirmations for change (default: 0)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
    argsman.AddArg("-enforcecanonical", "Enforce transaction scripts to use canonical PUSH operators (default: 1)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
#if HAVE_SYSTEM
    argsman.AddArg("-alertnotify=<cmd>", "Retired with the alert system. The setting is accepted and does nothing",
                   ArgsManager::ALLOW_ANY | ArgsManager::SENSITIVE, OptionsCategory::OPTIONS);
#endif
    argsman.AddArg("-blockminsize=<n>", "Set minimum block size in bytes (default: 0)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
    argsman.AddArg("-blockmaxsize=<n>", strprintf("Set maximum block size in bytes (default: %u)", MAX_BLOCK_SIZE_GEN/2),
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
    argsman.AddArg("-blockmaxsigsectionsize=<n>",
                   strprintf("Set the most bytes of signature sections taken into a block this node stakes, apart from "
                             "-blockmaxsize (default: %u, maximum: %u)",
                             DEFAULT_BLOCK_MAX_SIGSECTION_SIZE, MAX_BLOCK_SIGSECTION_SIZE),
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
    argsman.AddArg("-disableupdatecheck", "Optional: Disable update checks by wallet",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT | ArgsManager::SETTING_FREE,
                   OptionsCategory::OPTIONS);
    argsman.AddArg("-updatecheckinterval=<n>", "Optional: Check for updates every <n> hours (default: 120, minimum: 1)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
    argsman.AddArg("-updatecheckurl=<url>", "Optional: URL for the update version checks (ex: "
                                            "https://sub.domain.com/location/latest",
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-resetblockchaindata", "Reset blockchain data. This argument will remove all previous blockchain data",
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-loadblock=<file>", "Imports blocks from external file on startup. The path for the file if specified "
                                        "is relative to the data directory. Multiple -loadblock parameter instances may "
                                        "be used to load multiple files. They will be processed in the order specified on "
                                        "the command line.",
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-reindex", "Rebuild chain state and block index from the blk*.dat files on disk",
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-checkblocks=<n>", "How many blocks to verify at startup, counting back from the tip (default: 1000, 0 = none)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
    argsman.AddArg("-checklevel=<n>", "How thorough the startup block verification is (0-7, default: 1)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::OPTIONS);
    argsman.AddArg("-settings=<file>", strprintf("Specify path to dynamic settings data file. Can be disabled with"
                                                 " -nosettings. File is written at runtime and not meant to be edited by"
                                                 " users (use %s instead for custom settings). Relative paths will be"
                                                 " prefixed by datadir location. (default: %s)",
                                                 GRIDCOIN_CONF_FILENAME, GRIDCOIN_SETTINGS_FILENAME),
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-startupnotify=<cmd>", "Execute command on startup.", ArgsManager::ALLOW_ANY | ArgsManager::SENSITIVE,
                   OptionsCategory::OPTIONS);
    argsman.AddArg("-shutdownnotify=<cmd>", "Execute command immediately before beginning shutdown. The need for shutdown may be urgent,"
                                                " so be careful not to delay it long (if the command doesn't require interaction with the"
                                                " server, consider having it fork into the background).",
                    ArgsManager::ALLOW_ANY | ArgsManager::SENSITIVE, OptionsCategory::OPTIONS);


    // Staking
    argsman.AddArg("-enablesidestaking", "Enable side staking functionality (default: 0)",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT, OptionsCategory::STAKING);
    argsman.AddArg("-staking", "Allow wallet to stake if conditions to stake are met (default: 1)",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT | ArgsManager::SETTING_FREE,
                   OptionsCategory::STAKING);
    argsman.AddArg("-showorphans", "Include stale (orphaned) coinstake transactions in the transaction list",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::WALLET);
    argsman.AddArg("-minersleep=<n>", "Milliseconds the staking loop sleeps between rounds (default: 8000)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::STAKING);
    argsman.AddArg("-sidestake=<address,percent>", "Sidestake destination and allocation entry. There can be as many "
                                                   "specified as desired. Only six per stake can be sent. If more than "
                                                   "six are specified. Six are randomly chosen for each stake. Only active "
                                                   "if -enablesidestaking is set. These settings are overridden if "
                                                   "-sidestakeaddresses and -stakestakeallocations are set.",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT, OptionsCategory::STAKING);
    argsman.AddArg("-sidestakeaddresses=<address1,address2,...,addressN>", "Sidestake destination entry. There can be as many "
                                                   "specified as desired. Only six per stake can be sent. If more than "
                                                   "six are specified. Six are randomly chosen for each stake. Only active "
                                                   "if -enablesidestaking is set. If set along with -sidestakeallocations "
                                                   "overrides the -sidestake entries.",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT, OptionsCategory::STAKING);
    argsman.AddArg("-sidestakeallocations=percent1,percent2,...,percentN>", "Sidestake allocation entry. There can be as many "
                                                   "specified as desired. Only six per stake can be sent. If more than "
                                                   "six are specified. Six are randomly chosen for each stake. Only active "
                                                   "if -enablesidestaking is set. If set along with -sidestakeaddresses "
                                                   "overrides the -sidestake entries.",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT, OptionsCategory::STAKING);
    argsman.AddArg("-sidestakedescriptions=string1,string2,...,stringN>", "Sidestake entry description. There can be as many "
                                                                          "specified as desired. Only six per stake can be sent. "
                                                                          "If more than six are specified. Six are randomly chosen "
                                                                          "for each stake. Only active if -enablesidestaking is set. "
                                                                          "If set along with -sidestakeaddresses overrides the "
                                                                          "-sidestake entries.",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT, OptionsCategory::STAKING);
    argsman.AddArg("-enablestakesplit", "Enable unspent output spitting when staking to optimize staking efficiency "
                                        "(default: 0",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT | ArgsManager::SETTING_FREE,
                   OptionsCategory::STAKING);
    argsman.AddArg("-stakingefficiency=<percent>", "Specify target staking efficiency for stake splitting (default: 90, "
                                                   "clamped to [75, 98])",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT | ArgsManager::SETTING_FREE,
                   OptionsCategory::STAKING);
    argsman.AddArg("-minstakesplitvalue=<n>", strprintf("Specify minimum output value for post split output when stake "
                                                        "splitting (default: %" PRId64 "GRC)", MIN_STAKE_SPLIT_VALUE_GRC),
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT | ArgsManager::SETTING_FREE,
                   OptionsCategory::STAKING);
    argsman.AddArg("-reservebalance=<amt>", "Keep <amt> GRC unspent and unstaked (reserve). Applied live when changed.",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT | ArgsManager::SETTING_FREE,
                   OptionsCategory::STAKING);

    // Scraper
    argsman.AddArg("-scraper", "Activate scraper for statistics downloads. This will only work if the node has a wallet "
                               "key that is authorized by the network (default: 0).",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::SCRAPER);
    argsman.AddArg("-explorer", "Activate extended statistics file retention for the scraper. This will only work if the"
                                "node is authorized for scraping and the scraper is activated (default: 0)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::SCRAPER);
    argsman.AddArg("-scraperkey=<address>", "Manually specify scraper public key in address form. This is not necessary "
                                            "and will not work if the private key is not present in the scraper wallet file.",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::SCRAPER);

    // Researcher
    argsman.AddArg("-email=<email>", "Email address to use for CPID detection. Must match your BOINC account email",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::RESEARCHER);
    argsman.AddArg("-boincdatadir=<path>", "Path to the BOINC data directory for CPID detection when the BOINC client uses"
                                           " a non-default directory",
                   ArgsManager::ALLOW_ANY, OptionsCategory::RESEARCHER);
    argsman.AddArg("-forcecpid=<cpid>", "Override automatic CPID detection with the specified CPID",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::RESEARCHER);
    argsman.AddArg("-investor", "Disable CPID detection and do not participate in the research reward system (deprecated - "
                                "replaced by -noncruncher).",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::RESEARCHER);
    argsman.AddArg("-noncruncher", "Disable CPID detection and do not participate in the research reward system",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::RESEARCHER);
    argsman.AddArg("-pooloperator", "Skip pool CPID checks for staking nodes run by pool administrators",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::RESEARCHER);

    // Wallet
    argsman.AddArg("-keypool=<n>", strprintf("Set key pool size to <n> (default: %u for HD, %u for pre-HD wallets)", DEFAULT_KEYPOOL_SIZE, DEFAULT_KEYPOOL_SIZE_PRE_HD),
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::WALLET);
    argsman.AddArg("-rescan", "Rescan the block chain for missing wallet transactions",
                   ArgsManager::ALLOW_ANY, OptionsCategory::WALLET);
    argsman.AddArg("-rescanmrcrequests", "Rescan the block chain for missing mrc request transactions",
                   ArgsManager::ALLOW_ANY, OptionsCategory::WALLET);
#ifdef __linux__
    argsman.AddArg("-autounlocksocket=<path>", "Linux service units only: fetch the stake-only autounlock passphrase from "
                   "this socket after the wallet loads. Command line only.",
                   ArgsManager::ALLOW_ANY | ArgsManager::COMMAND_LINE_ONLY, OptionsCategory::WALLET);
#endif
#ifdef WIN32
    // AddArg takes the name up to the first '=', so the [=<path>] form would register
    // "-autounlockblob[". The help says the value may be left out.
    argsman.AddArg("-autounlockblob=<path>", "Unlock the wallet for staking only at startup from a DPAPI-protected "
                   "passphrase file (default <datadir>\\autounlock\\passphrase.dpapi when given without a value). "
                   "Command line only.",
                   ArgsManager::ALLOW_ANY | ArgsManager::COMMAND_LINE_ONLY, OptionsCategory::WALLET);
#endif
    argsman.AddArg("-salvagewallet", "Rebuild wallet.dat from what can be read of it: keys, seeds, key data, scripts "
                   "and address labels. A rescan finds the transactions again. The file as it was is kept as "
                   "wallet.<time>.bak",
                   ArgsManager::ALLOW_ANY, OptionsCategory::WALLET);
    argsman.AddArg("-zapwallettxes", "Delete all wallet transactions and only recover those parts of the blockchain through"
                                     " -rescan on startup",
                   ArgsManager::ALLOW_ANY, OptionsCategory::WALLET);
    argsman.AddArg("-coherencewalkmax=<n>",
                   strprintf("Cap on how far backward the Phase 2 startup chain-coherence walk will go "
                             "before giving up and requiring -reindex (default: %d). See issue #2865.",
                             GRC::DEFAULT_COHERENCE_WALK_MAX),
                   ArgsManager::ALLOW_ANY | ArgsManager::DEBUG_ONLY | ArgsManager::SETTING_FREE,
                   OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-walletbackupinterval=<n>", "DEPRECATED: Optional: Create a wallet backup every <n> blocks. Zero"
                                                " disables backups",
                   ArgsManager::ALLOW_ANY, OptionsCategory::WALLET);
    argsman.AddArg("-walletbackupintervalsecs=<n>", "Optional: Create a wallet backup every <n> seconds. Zero disables"
                                                    " backups (default: 86400)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::WALLET);
    argsman.AddArg("-backupdir=<path>", "Specify backup directory for wallet backups (default: walletbackups).",
                   ArgsManager::ALLOW_ANY, OptionsCategory::WALLET);
    argsman.AddArg("-maintainbackupretention", "Activate retention management of backup files (default: 0)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::WALLET);
    argsman.AddArg("-walletbackupretainnumfiles=<n>", "Number of newest backup files of each type to keep (default: 365 when "
                                                  "-walletbackupretainnumdays is not set either, otherwise 0). A backup is "
                                                  "kept if either setting keeps it. 0 keeps none by number, so "
                                                  "-walletbackupretainnumdays alone decides and older backups are deleted. "
                                                  "If at least one is given and none given is 7 or more, both count as 7.",
                   ArgsManager::ALLOW_ANY, OptionsCategory::WALLET);
    argsman.AddArg("-walletbackupretainnumdays=<n>", "Number of days of backups to keep (default: 365 when "
                                                  "-walletbackupretainnumfiles is not set either, otherwise 0). A backup is "
                                                  "kept if either setting keeps it. 0 keeps none by age, so "
                                                  "-walletbackupretainnumfiles alone decides and backups past that number "
                                                  "are deleted. If at least one is given and none given is 7 or more, "
                                                  "both count as 7.",
                   ArgsManager::ALLOW_ANY, OptionsCategory::WALLET);
    argsman.AddArg("-enableaccounts", "DEPRECATED: Enable accounting functionality (default: 0)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::WALLET);
    argsman.AddArg("-maxsigcachesize=<n>", strprintf("Set maximum size for signature cache, in entries "
                                                     "(default: %d, maximum: %d)",
                                                     DEFAULT_MAX_SIG_CACHE_SIZE, MAX_SIG_CACHE_ENTRIES),
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::WALLET);
    argsman.AddArg("-contractchangetoinputaddress", "Change from a contract transaction is returned to an input address "
                                                    "rather than creating a new change address (default: 0). Whatever "
                                                    "this setting, a vote returns its change to the address of its "
                                                    "largest single-key input, or to a new address if none has one.",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT | ArgsManager::SETTING_FREE,
                   OptionsCategory::WALLET);

    // Connections
    argsman.AddArg("-timeout=<n>", "Specify connection timeout in milliseconds (default: 5000)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::CONNECTION);
    argsman.AddArg("-peertimeout=<n>", "Specify p2p connection timeout in seconds. This option determines the amount of time"
                                       " a peer may be inactive before the connection to it is dropped. (minimum: 1, default:"
                                       " 45)",
                   ArgsManager::ALLOW_ANY | ArgsManager::DEBUG_ONLY | ArgsManager::SETTING_FREE,
                   OptionsCategory::CONNECTION);
    argsman.AddArg("-proxy=<ip:port>", "Connect through SOCKS5 proxy", ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT, OptionsCategory::CONNECTION);
    argsman.AddArg("-tor=<ip:port>", "Use proxy to reach Tor onion services (default: same as -proxy)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::CONNECTION);
    argsman.AddArg("-dns", "Allow DNS lookups for -addnode, -seednode and -connect",
                   ArgsManager::ALLOW_ANY, OptionsCategory::CONNECTION);
    argsman.AddArg("-addrlifespan=<n>", "Maximum age in days of the peer addresses returned in response to a getaddr "
                                        "message; older addresses are withheld (default: 7)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::CONNECTION);
    argsman.AddArg("-port=<port>", "Listen for connections on <port> (default: 32749 or testnet: 32748)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::CONNECTION);
    argsman.AddArg("-maxconnections=<n>", "Maintain at most <n> connections to peers (default: 125, upper limit of 950)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::CONNECTION);
    argsman.AddArg("-maxoutboundconnections=<n>", "Maximum number of outbound connections (default: 8)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::CONNECTION);
    argsman.AddArg("-maxmempool=<n>", "Keep the transaction memory pool below <n> megabytes (default: 300)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::NODE_RELAY);
    argsman.AddArg("-persistmempool", "Whether to keep this node's own unbroadcast transactions on "
                   "disk as they change and reload them on startup so they survive a restart (default: 1)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::NODE_RELAY);
    argsman.AddArg("-addnode=<ip>", "Add a node to connect to and attempt to keep the connection open",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::CONNECTION);
    argsman.AddArg("-connect=<ip>", "Connect only to the specified node(s)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::CONNECTION);
    argsman.AddArg("-seednode=<ip>", "Connect to a node to retrieve peer addresses, and disconnect",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::CONNECTION);
    argsman.AddArg("-externalip=<ip>", "Specify your own public address",
                   ArgsManager::ALLOW_ANY, OptionsCategory::CONNECTION);
    argsman.AddArg("-onlynet=<net>", "Make outgoing connections only through network <net> (IPv4, IPv6 or Tor). "
                                     "Incoming connections are not affected by this option. This option can be specified "
                                     "multiple times to allow multiple networks.",
                   ArgsManager::ALLOW_ANY, OptionsCategory::CONNECTION);
    argsman.AddArg("-discover", "Discover own IP address (default: 1 when listening and no -externalip)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::CONNECTION);
    argsman.AddArg("-listen", "Accept connections from outside (default: 1 if no -proxy or -connect)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::CONNECTION);
    argsman.AddArg("-bind=<addr>[:<port>][=onion]", "Bind to given address. Use [host]:port notation for IPv6",
                   ArgsManager::ALLOW_ANY, OptionsCategory::CONNECTION);
    argsman.AddArg("-dnsseed", "Find peers using DNS lookup (default: 1)",
                   ArgsManager::ALLOW_BOOL, OptionsCategory::CONNECTION);
    argsman.AddArg("-banscore=<n>", "Threshold for disconnecting misbehaving peers (default: 100)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::CONNECTION);
    argsman.AddArg("-bantime=<n>", strprintf("Default duration (in seconds) of manually configured bans (default: %u)",
                                             DEFAULT_MISBEHAVING_BANTIME),
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::CONNECTION);
    argsman.AddArg("-maxreceivebuffer=<n>",
                   strprintf("Maximum per-connection receive buffer, <n>*1000 bytes (default: %u, minimum: %u). "
                             "Each connection can hold this much in memory: 2 GB for 125 connections at the default",
                             DEFAULT_MAX_RECEIVE_BUFFER, MIN_MAX_RECEIVE_BUFFER),
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::CONNECTION);
    argsman.AddArg("-maxsendbuffer=<n>", "Maximum per-connection send buffer, <n>*1000 bytes (default: 1000)",
                   ArgsManager::ALLOW_ANY | ArgsManager::SETTING_FREE, OptionsCategory::CONNECTION);
#ifdef USE_UPNP
#if USE_UPNP
    argsman.AddArg("-upnp", "Use UPnP to map the listening port. Ignored when not listening, "
                            "which -connect and -proxy imply (default: 1)",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT, OptionsCategory::CONNECTION);
#else
    argsman.AddArg("-upnp", "Use UPnP to map the listening port. Ignored when not listening, "
                            "which -connect and -proxy imply (default: 0)",
                   ArgsManager::ALLOW_ANY | ArgsManager::IMMEDIATE_EFFECT, OptionsCategory::CONNECTION);
#endif
#else
    hidden_args.emplace_back("-upnp");
#endif

    // RPC
    argsman.AddArg("-server", "Accept command line and JSON-RPC commands",
                   ArgsManager::ALLOW_ANY, OptionsCategory::RPC);
    argsman.AddArg("-multiprocess",
                   "Run in multiprocess mode (RFC #2937): the daemon also listens on an AF_UNIX "
                   "socket in the IPC directory (-ipcdir, default the data directory) and serves the GUI over IPC; the GUI (started "
                   "separately with -multiprocess) connects to it instead of running core in-process. "
                   "Default: off (monolithic).",
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-ipcdir=<dir>",
                   "Directory for the IPC socket and cookie (default: the data directory). Relative "
                   "paths are resolved against the data directory.",
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-ipcattachgroup=<group>",
                   "Also admit IPC clients in this group (the different-account service). Needs -ipcdir, set to "
                   "a directory other than the data directory: the group is given access to the IPC directory. "
                   "Unset: only this process's own user.",
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-ipclogtrace",
                   "Log the full request and response payload of every IPC call. This includes "
                   "arguments, so anything passed over the wallet interfaces -- passphrases and "
                   "seed phrases among them -- is written to debug.log in the clear. Diagnostic "
                   "use only, on a wallet you are willing to expose. Deliberately separate from "
                   "-debug: no logging category, including -debug=all, enables this (default: 0).",
                   ArgsManager::ALLOW_BOOL | ArgsManager::DEBUG_ONLY, OptionsCategory::DEBUG_TEST);
    argsman.AddArg("-rpcuser=<user>", "Username for JSON-RPC connections",
                   ArgsManager::ALLOW_ANY | ArgsManager::SENSITIVE, OptionsCategory::RPC);
    argsman.AddArg("-rpcwait", "Wait for RPC server to start.",
                   ArgsManager::ALLOW_ANY, OptionsCategory::RPC);
    argsman.AddArg("-rpcwaittimeout=<n>", strprintf("Timeout in seconds to wait for the RPC server to start, or 0 for no "
                                                    "timeout. (default: %d)", DEFAULT_WAIT_CLIENT_TIMEOUT),
                   ArgsManager::ALLOW_INT, OptionsCategory::RPC);
    argsman.AddArg("-rpcpassword=<pw>", "Password for JSON-RPC connections",
                   ArgsManager::ALLOW_ANY | ArgsManager::SENSITIVE, OptionsCategory::RPC);
    argsman.AddArg("-rpcport=<port>", strprintf("Listen for JSON-RPC connections on <port> (default: %u, testnet: %u)",
                                                defaultBaseParams->RPCPort(), testnetBaseParams->RPCPort()),
                   ArgsManager::ALLOW_ANY, OptionsCategory::RPC);
    argsman.AddArg("-rpcallowip=<ip>", "Allow JSON-RPC connections from the specified IP address, "
                   "subnet (1.2.3.4/24 or 1.2.3.4/255.255.255.0) or wildcard pattern (1.2.3.*). "
                   "May be given more than once. Note that setting this without -rpcbind also "
                   "opens the RPC port on all interfaces",
                   ArgsManager::ALLOW_ANY, OptionsCategory::RPC);
    argsman.AddArg("-rpcbind=<addr>[:port]", "Bind the JSON-RPC listener to the given address, "
                   "optionally on a specific port. May be given more than once. Each entry binds "
                   "exactly what it names, so an IPv6 entry does NOT also accept IPv4 -- pass both "
                   "-rpcbind=:: and -rpcbind=0.0.0.0 to listen on each. When unset the listener "
                   "uses loopback, or all interfaces (dual-stack) if -rpcallowip is set",
                   ArgsManager::ALLOW_ANY, OptionsCategory::RPC);
    argsman.AddArg("-rpcconnect=<ip>", "Send commands to node running on <ip> (default: 127.0.0.1)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::RPC);
    argsman.AddArg("-rpcserviceuser=<user>", "RPC client: also accept an RPC listener owned by <user>. Honoured only "
                   "from a configuration file owned by root (Windows: SYSTEM or Administrators) that nobody else "
                   "can write; for administering the system service.",
                   ArgsManager::ALLOW_ANY, OptionsCategory::RPC);
    argsman.AddArg("-rpcskiplistenercheck", "RPC client: send requests without identifying the owner of the RPC listener "
                   "(not recommended: what the client sends, credentials included, then goes to whatever "
                   "program holds the RPC address).",
                   ArgsManager::ALLOW_BOOL | ArgsManager::COMMAND_LINE_ONLY, OptionsCategory::RPC);
    argsman.AddArg("-stdinwalletpassphrase", "RPC client: read the wallet passphrase(s) of walletpassphrase, "
                   "walletpassphrasechange, encryptwallet, setautounlock or clearautounlock from standard input, "
                   "one line each, instead of the command line. A UTF-8 byte-order mark at the start of the input is "
                   "ignored.",
                   ArgsManager::ALLOW_BOOL | ArgsManager::COMMAND_LINE_ONLY, OptionsCategory::RPC);
    argsman.AddArg("-stdinelevate", "RPC client: read the wallet passphrase from standard input (one line) and send "
                   "it with the request, so this one command may use the wallet's keys while the wallet stays "
                   "unlocked for staking only. A UTF-8 byte-order mark at the start of the input is ignored.",
                   ArgsManager::ALLOW_BOOL | ArgsManager::COMMAND_LINE_ONLY, OptionsCategory::RPC);
    argsman.AddArg("-stdin", "RPC client: read the remaining parameters from standard input, one per line until the "
                   "end of the input, after any passphrase lines. For key material such as a private key or a seed "
                   "phrase, which other users can read on the command line.",
                   ArgsManager::ALLOW_BOOL | ArgsManager::COMMAND_LINE_ONLY, OptionsCategory::RPC);
    argsman.AddArg("-rpcthreads=<n>", "Set the number of threads to service RPC calls (default: 4)",
                   ArgsManager::ALLOW_ANY, OptionsCategory::RPC);
    argsman.AddArg("-rpcservertimeout=<n>", strprintf("Close an RPC connection that has been idle "
                   "for this many seconds; 0 disables (default: %d)", DEFAULT_RPC_SERVER_TIMEOUT),
                   ArgsManager::ALLOW_ANY, OptionsCategory::RPC);

#if HAVE_DECL_FORK
    argsman.AddArg("-daemon",
                   strprintf("Run in the background as a daemon and accept commands (default: %d)", DEFAULT_DAEMON),
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    argsman.AddArg("-daemonwait",
                   strprintf("Wait for initialization to be finished before exiting. "
                             "This implies -daemon (default: %d)", DEFAULT_DAEMONWAIT),
                   ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
#else
    hidden_args.emplace_back("-daemon");
    hidden_args.emplace_back("-daemonwait");
#endif

#ifdef WIN32
    // gridcoinresearchd reads it from the command line before the arguments are parsed
    // (util::winsvc::HasServiceFlag), so that it reaches the service manager in time. It is
    // registered so that the parse accepts it.
    argsman.AddArg("-service", "Run as the Windows service that gridcoin-service.exe install sets up. Only the service "
                   "control manager starts the core this way. Command line only.",
                   ArgsManager::ALLOW_BOOL | ArgsManager::COMMAND_LINE_ONLY, OptionsCategory::OPTIONS);
    argsman.AddArg("-allowunsafeimagedir", "Developers only: with -service or -multiprocess, start even when an account "
                   "other than the administrators (and, without -service, this one) can change this program or a "
                   "directory above it, and log a warning instead. Command line only.",
                   ArgsManager::ALLOW_BOOL | ArgsManager::DEBUG_ONLY | ArgsManager::COMMAND_LINE_ONLY,
                   OptionsCategory::DEBUG_TEST);
#endif

    // Additional hidden options
    hidden_args.emplace_back("-devbuild");
    hidden_args.emplace_back("-scrapersleep");
    hidden_args.emplace_back("-activebeforesb");

    // Feature-specific consensus-height test overrides. Each entry pairs with a
    // gArgs.GetArg(...) call in the corresponding IsXxxEnabled helper in
    // chainparams.h. Registering them here suppresses the "argument not
    // registered" startup warning when a regtest node sets the height via the
    // override.
    hidden_args.emplace_back("-pollmultiaddressheight");
    hidden_args.emplace_back("-autogreylistdeepcopyheight");
    hidden_args.emplace_back("-autogreylisttotalcreditfixheight");
    hidden_args.emplace_back("-autogreylistredesignheight");

    // This puts hidden options in the form of -clear<type>history, where <type> is the contract types that have a
    // registry with a backing db. This is currently beacon, project, protocol, scraper, sidestake (from V13),
    // pool_register and pool_approve (one pool registry), and poll and vote (one poll registry, from V11; either
    // -clearpollhistory or -clearvotehistory clears both of its dbs).
    for (const auto& contract_type : GRC::RegistryBookmarks::CONTRACT_TYPES_WITH_REG_DB) {
        std::string history_arg = "-clear" + GRC::Contract::Type::ToString(contract_type) + "history";

        hidden_args.emplace_back(history_arg);
    }

    // Also allow the -clearallregistryhistory hidden argument to support clearing all of the registries.
    hidden_args.emplace_back("-clearallregistryhistory");

    // The legacy poll store (polls below V11): -clearlegacypollhistory clears it at startup, and -legacypollfloor
    // moves its floor from the research-age height.
    hidden_args.emplace_back("-clearlegacypollhistory");
    hidden_args.emplace_back("-legacypollfloor");

    // -boinckey should now be removed entirely. It is put here to prevent the executable erroring out on
    // an invalid parameter for old clients that may have left the argument in.
    hidden_args.emplace_back("-boinckey");

    hidden_args.emplace_back("-printstakemodifier");
    hidden_args.emplace_back("-printpriority");
    hidden_args.emplace_back("-printkeypool");

    // -limitfreerelay is probably destined for the trash-heap on the next fee rewrite.
    hidden_args.emplace_back("-limitfreerelay");

    // Rob?
    hidden_args.emplace_back("-autoban");

    // These probably should be removed
    hidden_args.emplace_back("-printcoinage");
    // Same family as the four above, and missed when they were registered: each
    // of these dumps state and then aborts startup, so they are debug tools that
    // have been unreachable rather than options anyone relies on.
    hidden_args.emplace_back("-printblock");
    hidden_args.emplace_back("-printblockindex");
    hidden_args.emplace_back("-printblocktree");
    hidden_args.emplace_back("-loadblockindextest");
    hidden_args.emplace_back("-privdb");

    // This is hidden because it defaults to true and should NEVER be changed unless you know what you are doing.
    hidden_args.emplace_back("-flushwallet");

    hidden_args.emplace_back("-upgradewallet");

    // Regtest keeps the wallet database in memory, so a regtest node cannot be
    // restarted on its wallet, cannot encrypt it for real and cannot salvage
    // it. This puts the regtest wallet on disk, in the real database
    // environment, for the functional tests of those paths. The other networks
    // always have it on disk and ignore the argument.
    hidden_args.emplace_back("-diskwallet");

    // Regtest override for the V15 (on-chain pool
    // registration, issue #1783) activation height. Default chainparams
    // value is std::numeric_limits<int>::max() until pinned by a follow-up
    // release; this arg lets dev runs activate POOL contracts early so the
    // full lifecycle can be exercised end-to-end. Read via GetBlockV15Height
    // in chainparams.cpp.
    hidden_args.emplace_back("-blockv15height");

    // Regtest override for the v16 gate, the height from which the rules of the
    // post-quantum transition apply. The chain's value is
    // std::numeric_limits<int>::max() until a release sets it. Read through
    // GetBlockV16Height() in chainparams.cpp. It must not be below
    // -blockv15height: AppInit2 refuses to start otherwise.
    hidden_args.emplace_back("-blockv16height");

    // Regtest override for the message contract disable height.
    // The default chainparams value is std::numeric_limits<int>::max() until
    // pinned by a follow-up release; the arg lets dev runs disable message contracts
    // early so the validation can be tested.
    hidden_args.emplace_back("-messagecontractdisableheight");

    // Regtest override for the PENDING / OPEN expiration
    // window on POOL contracts (issue #1783). Default chainparams value is
    // 28800 blocks (~30 days at mainnet ~90s spacing); this arg shortens
    // the window so dev runs can exercise expiration boundaries without
    // waiting weeks. Ignored on mainnet and testnet, like every hidden
    // consensus override (ConsensusOverridesAllowed()), because it is
    // CONSENSUS-AFFECTING — nodes with differing values disagree on
    // POOL_REGISTER admission across expiration boundaries and fork.
    // Read via GetPendingPoolRetention in chainparams.cpp.
    hidden_args.emplace_back("-pendingpoolretention");

    SetupChainParamsBaseOptions(argsman);

    // Add the hidden options
    // Removed options, still accepted so that a node whose config or command
    // line carries them starts instead of dying on "invalid parameter". The RPC
    // server logs a warning for each one it finds set.
    hidden_args.emplace_back("-rpcssl");
    hidden_args.emplace_back("-rpcsslcertificatechainfile");
    hidden_args.emplace_back("-rpcsslprivatekeyfile");
    hidden_args.emplace_back("-rpcsslciphers");

    // -socks is also a removed option, but unlike the -rpcssl group it is
    // refused rather than warned about: AppInit2 returns InitError when it is
    // set, because silently ignoring a SOCKS-version setting is a privacy risk.
    // That guard only works if the option parses at all -- while unregistered, a
    // -socks in the config file is dropped before AppInit2 can test for it, and
    // on the command line it dies as "Invalid parameter" instead of explaining
    // itself.
    hidden_args.emplace_back("-socks");

    argsman.AddHiddenArgs(hidden_args);
}

std::string VersionMessage()
{
    // Note: this prints the version of the binary. It does not necessarily
    // match the version of the running wallet when using the CLI to invoke
    // RPC functions on a remote server.
    //
    return "Gridcoin Core " + FormatFullVersion() + "\n";
}

/** Sanity checks
 *  Ensure that Bitcoin is running in a usable environment with all
 *  necessary library support.
 */
bool InitSanityCheck()
{
    // The below sanity check is still required for OpenSSL via key.cpp until Bitcoin's secp256k1 is ported over. For now we have
    // only ported the accelerated hashing.
    if(!ECC_InitSanityCheck()) {
        InitError("OpenSSL appears to lack support for elliptic curve cryptography. For more "
                  "information, visit https://en.bitcoin.it/wiki/OpenSSL_and_EC_Libraries");
        return false;
    }

    if (!Random_SanityCheck()) {
        return InitError("OS cryptographic RNG sanity check failure. Aborting.");
    }

    return true;
}

#if HAVE_SYSTEM
static void StartupNotify(const ArgsManager& args)
{
    std::string cmd = args.GetArg("-startupnotify", "");
    if (!cmd.empty()) {
        std::thread t(runCommand, cmd);
        t.detach(); // thread runs free
    }
}
#endif

/**
 * Whether the node runs on the DEFAULT data directory because none was chosen.
 * An explicit -datadir is a choice even when it names the default path. Asks
 * what GetDataDirPath() and CheckDataDirOption() ask, so an empty -datadir counts
 * as the default, which is where it resolves: -datadir= (a wrapper's
 * -datadir=$DIR with DIR unset) chooses nothing. IsArgSet() would call it explicit.
 */
static bool DataDirIsDefault()
{
    return gArgs.GetArg("-datadir", "").empty();
}

/**
 * Initialize global loggers.
 *
 * Note that this is called very early in the process lifetime, so you should be
 * careful about what global state you rely on here.
 */
void InitLogging()
{
    // Report the data directory on stderr before the log file is opened. The log
    // lives inside the data directory, so when that directory is the problem --
    // for example a sandbox default that resolves to tmpfs -- every record of
    // which directory was used disappears along with it. ASCII only: this can
    // reach a Windows console.
    const fs::path resolved_data_dir = GetDataDir();

    // Only speak up when the DEFAULT directory is the problem. Nobody chose it, so
    // AppInit2 refuses to start on it, and debug.log lives inside it: a volatile
    // default takes every record of itself with it, which makes it the case worth
    // a line on stderr before logging starts. Reporting the path unconditionally
    // was noise on every normal start. The line only names the directory; the
    // node's refusal says what that costs and what to do about it.
    //
    // An explicit -datadir on tmpfs is the operator's choice, so the node runs,
    // and its AppInit2 records the choice in debug.log instead. Keeping that case
    // off stderr is not cosmetic: the functional test framework passes -datadir
    // for every node and treats any stderr output as a failure, correctly, so on
    // a host whose /tmp is tmpfs this line used to fail every test that stops its
    // node through the framework. The predicate is the refusal's: DataDirIsDefault().
    if (DataDirIsDefault() && fsbridge::IsVolatileFilesystem(resolved_data_dir)) {
        fputs(strprintf("WARNING: the default data directory %s is on a temporary filesystem "
                        "(tmpfs/ramfs).\n",
                        resolved_data_dir.string()).c_str(), stderr);
    }

    // This is needed because it is difficult to inject the equivalent of -nodebuglogfile in the testing suite for
    // console only logging, so in the testing suite, -debuglogfile=none is used.
    if (gArgs.IsArgNegated("-debuglogfile") || gArgs.GetArg("-debuglogfile", DEFAULT_DEBUGLOGFILE) == "none") {
        LogInstance().m_print_to_file = false;
    } else {
        LogInstance().m_print_to_file = true;
    }

    LogInstance().m_file_path = AbsPathForConfigVal(gArgs.GetArg("-debuglogfile", DEFAULT_DEBUGLOGFILE));
    LogInstance().m_print_to_console = gArgs.GetBoolArg("-printtoconsole");
    LogInstance().m_log_timestamps = gArgs.GetBoolArg("-logtimestamps", true);
    LogInstance().m_log_time_micros = gArgs.GetBoolArg("-logtimemicros", DEFAULT_LOGTIMEMICROS);
    LogInstance().m_log_threadnames = gArgs.GetBoolArg("-logthreadnames", DEFAULT_LOGTHREADNAMES);

    fLogIPs = gArgs.GetBoolArg("-logips", DEFAULT_LOGIPS);

    if (LogInstance().m_print_to_file)
    {
        // Only shrink debug file at start if log archiving is set to false.
        if (!gArgs.GetBoolArg("-logarchivedaily", true) && gArgs.GetBoolArg("-shrinkdebugfile", LogInstance().DefaultShrinkDebugFile()))
        {
            // Do this first since it both loads a bunch of debug.log into memory,
            // and because this needs to happen before any other debug.log printing
            LogInstance().ShrinkDebugFile();
        }
    }

    if (gArgs.IsArgSet("-debug"))
    {
        // Special-case: if -debug=0/-nodebug is set, turn off debugging messages
        std::vector<std::string> categories;

        if (gArgs.GetArgs("-debug").size())
        {
            for (auto const& sSubParam : gArgs.GetArgs("-debug"))
            {
                categories.push_back(sSubParam);
            }
        }

        if (std::none_of(categories.begin(), categories.end(),
            [](std::string cat){return cat == "0" || cat == "none";}))
        {
            for (const auto& cat : categories)
            {
                if (!LogInstance().EnableCategory(cat))
                {
                    InitWarning(strprintf("Unsupported logging category %s=%s.", "-debug", cat));
                }
            }
        }
    }

    std::vector<std::string> excluded_categories;

    if (gArgs.GetArgs("-debugexclude").size())
    {
        for (auto const& sSubParam : gArgs.GetArgs("-debugexclude"))
        {
            excluded_categories.push_back(sSubParam);
        }
    }

    // Now remove the logging categories which were explicitly excluded
    for (const std::string& cat : excluded_categories)
    {
        if (!LogInstance().DisableCategory(cat))
        {
            InitWarning(strprintf("Unsupported logging category %s=%s.", "-debugexclude", cat));
        }
    }

    if (!LogInstance().StartLogging())
    {
        // Only the secure open (the multiprocess GUI) goes on without a file after a failure; any other failure
        // leaves logging buffered, as it always has.
        if (LogInstance().m_file_open_failed) {
            tfm::format(std::cerr, "Could not open debug log file %s; logging to the file is off.\n",
                        LogInstance().m_file_path.string());
        }
    }

    if (!LogInstance().m_log_timestamps)
    {
        LogPrintf("Startup time: %s\n", FormatISO8601DateTime(GetTime()));
    }

    LogPrintf("Default data directory %s\n", GetDefaultDataDir().string());
    LogPrintf("Using data directory %s\n", GetDataDir().string());

    std::string build_type;
#ifdef DEBUG
    build_type = "debug build";
#else
    build_type = "release build";
#endif
    LogPrintf(PACKAGE_NAME " version %s (%s)", FormatFullVersion(), build_type);
}

bool PayTxFeeWarnsAtStartup(CAmount rate)
{
    // The highest rate settxfee and changesettings accept. A higher rate from
    // a file or the command line is still used, so the warning is all that
    // tells the user.
    return rate > MaxTxFeeRate();
}

void ApplyRwSettingSideEffect(const std::string& name)
{
    if (name == "proxy") {
        // Enable/redirect the SOCKS proxy live from the current -proxy value.
        // After an erase that is whatever the command line or config file sets,
        // if anything. An empty value applies nothing: netbase has no primitive
        // to clear a live proxy, so disabling is (as it always was) effective on
        // restart.
        const std::string proxy_arg = gArgs.GetArg("-proxy", "");
        if (!proxy_arg.empty()) {
            CService addrProxy(LookupNumeric(proxy_arg.c_str(), 9050));
            if (addrProxy.IsValid()) {
                if (!IsLimited(NET_IPV4)) SetProxy(NET_IPV4, addrProxy);
                if (!IsLimited(NET_IPV6)) SetProxy(NET_IPV6, addrProxy);
                SetNameProxy(addrProxy);
            }
        }
    } else if (name == "upnp") {
#ifdef USE_UPNP
        // USE_UPNP is only defined when UPnP support is compiled in; without it
        // there is nothing to toggle and SetUseUPnP/MapPort do not apply.
        if (g_connman) {
            // Apply the same rule AppInit2 applies at startup: mapping a port we
            // do not listen on is pointless, so -connect or -proxy keeps the
            // mapping off. That startup rule is a SoftSetBoolArg, which only
            // covers the initial config -- an explicit runtime change, such as
            // ticking the GUI checkbox, would otherwise walk straight past it and
            // start the port-map thread anyway.
            const bool listening = gArgs.GetBoolArg("-listen", true);
            g_connman->SetUseUPnP(listening && gArgs.GetBoolArg("-upnp", USE_UPNP));
            MapPort(); // starts or stops the port-map thread to match the flag
        }
#endif
    } else if (name == "reservebalance") {
        // Empty/unset → 0 (no reserve). ParseMoney fills reserve on success.
        int64_t reserve = 0;
        const std::string reserve_arg = gArgs.GetArg("-reservebalance", "");
        if (reserve_arg.empty() || ParseMoney(reserve_arg, reserve)) {
            nReserveBalance = reserve;
        }
    }
    // else: pull-model setting (staking cluster, disableupdatecheck, ...) whose
    // consumers re-read gArgs on use; nothing to apply here.
}

bool ChangeSettings(const std::vector<std::pair<std::string, std::string>>& settings,
                    bool& requires_restart_out,
                    std::vector<std::string>& no_change_out,
                    std::vector<std::string>& immediate_out,
                    std::vector<std::string>& requires_restart_list_out,
                    bool& invalid_input_out,
                    bool& elevation_required_out,
                    std::string& error_out)
{
    // Reset all outputs so results are well-defined even if the caller reuses
    // the vectors across calls (or on an early-return failure).
    requires_restart_out = false;
    no_change_out.clear();
    immediate_out.clear();
    requires_restart_list_out.clear();
    error_out.clear();
    elevation_required_out = false;
    // Phase-1 failures are caller/validation errors; a phase-2 storage failure
    // flips this back to false.
    invalid_input_out = true;

    // -------- name ------------ value - value_changed - immediate_effect
    std::map<std::string, std::tuple<std::string, bool, bool>> valid_settings;

    // Phase 1: fully validate (name and, for the knobs that would break on
    // restart, the value) before mutating anything.
    for (const auto& setting : settings) {
        const std::string& name = setting.first;
        const std::string& value = setting.second;

        if (name.empty() || name[0] == '-') {
            error_out = "Incorrectly formatted setting name: '" + name + "'";
            return false;
        }

        std::optional<unsigned int> flags = gArgs.GetArgFlags('-' + name);
        if (!flags) {
            error_out = "Invalid setting: " + name;
            return false;
        }

        // A GUI option stored in the node's settings would be a second, node-side copy that the -multiprocess GUI
        // never reads. An empty value is still accepted, so an entry stored by an older build can be erased.
        if (!value.empty() && std::find(GUI_ONLY_ARGS.begin(), GUI_ONLY_ARGS.end(), '-' + name) != GUI_ONLY_ARGS.end()) {
            error_out = "Not a node setting (it belongs to the GUI): " + name;
            return false;
        }

        // A Refuse-class setting cannot be set here at all. An empty value is still accepted
        // and erases an entry an older build or an edit of the file left in the settings file.
        // That erase is never a change to the running value, which the file did not supply.
        const SettingClass setting_class = gArgs.GetSettingClass(name);
        const bool erase_refused = setting_class == SettingClass::REFUSE && value.empty();
        if (setting_class == SettingClass::REFUSE && !value.empty()) {
            if (*flags & ArgsManager::COMMAND_LINE_ONLY) {
                error_out = "Refused setting: " + name + " can be set only on the command line";
            } else {
                error_out = "Refused setting: " + name + " can be set only in gridcoinresearch.conf or on the command line";
            }
            return false;
        }

        // Value validation for the push-model network/staking knobs whose bad
        // value would otherwise persist and fail at the next startup (the config
        // consumers assert/InitError on a malformed value). An empty value erases
        // and needs no check. GetBoolArg/GetArg coerce the rest leniently.
        if (!value.empty()) {
            if (name == "proxy" && !CService(LookupNumeric(value.c_str(), 9050)).IsValid()) {
                error_out = "Invalid proxy address: " + value;
                return false;
            }
            if (name == "reservebalance") {
                int64_t parsed = 0;
                if (!ParseMoney(value, parsed)) {
                    error_out = "Invalid reservebalance amount: " + value;
                    return false;
                }
            }
            if (name == "paytxfee") {
                int64_t parsed = 0;
                if (!ParseMoney(value, parsed)) {
                    error_out = "Invalid paytxfee amount: " + value;
                    return false;
                }
                if (parsed > MaxTxFeeRate()) {
                    error_out = "paytxfee " + value + " above maximum " + FormatMoney(MaxTxFeeRate());
                    return false;
                }
            }
        }

        // GetArg is overloaded; one of these succeeds (matches the changesettings RPC).
        std::string current_value;
        try {
            current_value = gArgs.GetArg(name, "never_used_default");
        } catch (...) {
            current_value = ToString(gArgs.GetArg(name, 1));
        }

        // An erase of a setting that is not set changes nothing: the sentinel
        // default above would otherwise differ from the empty value. A value
        // forced empty is set, and already reads empty, so erasing it is no
        // change either and it stays forced.
        const bool value_changed = !erase_refused && current_value != value
                                   && (!value.empty() || gArgs.IsArgSet(name));

        // An Elevate-class setting needs the wallet passphrase authority when the running value
        // changes, or when the stored entry would (a value already in effect from the command line
        // or the config file is still a new entry in the settings file).
        if (setting_class == SettingClass::ELEVATE && !HoldsElevation()) {
            const util::SettingsValue new_entry = value.empty() ? util::SettingsValue() : util::SettingsValue(value);
            if (value_changed || getRwSetting(name).write() != new_entry.write()) {
                error_out = "Changing " + name + " needs the wallet passphrase: unlock the wallet fully, "
                            "or send the passphrase with this request";
                invalid_input_out = false;
                elevation_required_out = true;
                return false;
            }
        }

        const bool immediate_effect = *flags & ArgsManager::IMMEDIATE_EFFECT;

        if (!valid_settings.insert(std::make_pair(
                name, std::make_tuple(value, value_changed, immediate_effect))).second) {
            error_out = "The same setting was specified more than once: " + name;
            return false;
        }
    }

    // Phase 2: apply. A failure here is a storage error, not a caller error.
    invalid_input_out = false;
    for (const auto& setting : valid_settings) {
        const std::string& name = setting.first;
        const std::string& value = std::get<0>(setting.second);
        const bool value_changed = std::get<1>(setting.second);
        const bool immediate_effect = std::get<2>(setting.second);

        // param is what we report back to the caller, so mask the value of a
        // setting declared SENSITIVE -- rpcuser and rpcpassword today. The stored
        // and applied value below is the real one; only the echo is reduced.
        // Same "****" convention ArgsManager::LogArgs uses at startup.
        //
        // The reply travels further than the request did: over the RPC socket to
        // whatever the caller pipes it into, and, in multiprocess builds, across
        // the IPC boundary to the GUI. Echoing a credential the caller already
        // knows still multiplies the number of places it comes to rest.
        const std::optional<unsigned int> echo_flags = gArgs.GetArgFlags('-' + name);
        const bool sensitive = echo_flags && (*echo_flags & ArgsManager::SENSITIVE);
        const std::string param = name + "=" + (sensitive ? "****" : value);

        // An empty value erases the setting; a null SettingsValue removes the key
        // from gridcoinsettings.json.
        //
        // A changed value is applied to the running args in the same step
        // (apply_to_running_args), before RwSettingsUpdated is emitted. A listener
        // that reads the setting during the emission therefore reads the new
        // value: the side-stake registry reloads its keys there, and a forced
        // value outranks the read-write settings. If the write fails, the
        // read-write and the running value are both left as they were.
        //
        // Erasing must also drop any value forced into the running args, not force
        // an empty one. A forced value outranks every other source, and an empty
        // string reads as true for a boolean arg, so "enablesidestaking=" used to
        // switch side staking ON for the rest of the session. Cleared, the arg
        // falls back to the command line, then the config file, then its default.
        // That includes a value init soft-set at startup for this same arg, which
        // is forced too.
        //
        // An erase of a value that already reads empty is not a change, so it is
        // stored without apply_to_running_args, and a forced empty value stays in
        // place. Its main in-tree source is researcher.cpp's ForceSetArg("-email",
        // email) on a switch to pool or non-cruncher mode, which passes an empty
        // email. A non-empty value researcher.cpp forces (-email, -noncruncher) is
        // cleared by an erase like any other.
        if (!updateRwSetting(name, value.empty() ? util::SettingsValue() : util::SettingsValue(value),
                             /*apply_to_running_args=*/value_changed)) {
            error_out = "Error storing setting in read-write settings file: " + name;
            return false;
        }

        if (value_changed) {
            if (immediate_effect) {
                ApplyRwSettingSideEffect(name);
                immediate_out.push_back(param);
            } else {
                requires_restart_list_out.push_back(param);
                requires_restart_out = true;
            }
        } else {
            no_change_out.push_back(param);
        }
    }

    return true;
}

void ThreadAppInit2(ThreadHandlerPtr th)
{
    // Make this thread recognisable
    RenameThread("grc-appinit2");
    util::ThreadSetInternalName("grc-appinit2");

    bGridcoinCoreInitComplete = false;

    LogPrintf("Initializing Core...");

    if (!AppInit2(th)) {
        SetShutdownRequested();
    }

    LogPrintf("Core Initialized...");

    bGridcoinCoreInitComplete = true;
}





CKey GetRegtestPremineKey()
{
    // Genesis coinbase pays 10 UTXOs to the P2PKH of the secp256k1
    // privkey-scalar=1 compressed pubkey (HASH160 751e76e8...).
    const unsigned char kRegtestSecret[32] = {
        0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
        0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1
    };
    CKey regtest_key;
    regtest_key.Set(kRegtestSecret, kRegtestSecret + 32, /*fCompressedIn=*/true);
    return regtest_key;
}

static bool RegtestWalletInMemory()
{
    return Params().IsMockableChain() && !gArgs.GetBoolArg("-diskwallet", false);
}

void PlantRegtestPremineKey(CWallet* pwallet)
{
    Assert(pwallet);

    // Plant the private key matching the regtest genesis premine into the
    // wallet on every -regtest start so the staker can spend it. The BDB env
    // is mocked (in-memory) under regtest, so this re-runs each start and the
    // key is never persisted to disk. A wallet on disk (-diskwallet) takes the
    // key as it takes any other, so the first start writes it to the wallet
    // file, with a creation time before genesis, and the later starts find it
    // there and neither plant nor scan.
    //
    // Acquire cs_main before cs_wallet (canonical order; ScanForWalletTransactions
    // below also takes LOCK2(cs_main, cs_wallet)). Holding both up front avoids the
    // cs_wallet -> cs_main inversion that -DENABLE_DEBUG_LOCKORDER would flag.
    LOCK2(cs_main, pwallet->cs_wallet);
    const CKey regtest_key = GetRegtestPremineKey();
    if (!regtest_key.IsValid()) {
        LogPrintf("ERROR: regtest premine key did not validate");
    } else if (!pwallet->HaveKey(regtest_key.GetPubKey().GetID())) {
        bool planted = false;
        if (RegtestWalletInMemory()) {
            planted = pwallet->AddKeyPubKey(regtest_key, regtest_key.GetPubKey());
        } else {
            // The creation time goes to the wallet file with the key.
            pwallet->LoadKeyMetadata(regtest_key.GetPubKey(), CKeyMetadata(1));
            planted = pwallet->AddKey(regtest_key);
        }

        if (!planted) {
            LogPrintf("ERROR: failed to plant regtest premine key");
        } else {
            // Force nTimeFirstKey down to before genesis so
            // ScanForWalletTransactions doesn't skip the genesis block
            // via its wallet-birthday optimization (regtest genesis nTime
            // is 1296688602; the wallet was created "now", so without
            // this nudge the scan would skip all of history).
            pwallet->LoadKeyMetadata(regtest_key.GetPubKey(), CKeyMetadata(1));

            LogPrintf("regtest: planted premine private key, address %s",
                      EncodeDestination(regtest_key.GetPubKey().GetID()));
            // Genesis is loaded before the key is in the wallet, so the
            // wallet has no record of the premine coinbase outputs. Walk
            // the chain from genesis to surface them. pindexGenesisBlock
            // is GUARDED_BY(cs_main), already held via the LOCK2 above.
            if (pindexGenesisBlock) {
                int n = pwallet->ScanForWalletTransactions(pindexGenesisBlock, /*fUpdate=*/true);
                LogPrintf("regtest: scanned %d wallet transactions after premine key plant", n);
            }
        }
    }
}

/** Initialize Gridcoin.
 *  @pre Parameters should be parsed and config file should be read.
 */
bool AppInit2(ThreadHandlerPtr threads)
{
    g_timer.InitTimer("init", false);

    // ********************************************************* Step 1: setup
#ifdef _MSC_VER
    // Turn off Microsoft heap dump noise
    _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_WARN, CreateFileA("NUL", GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, 0));
#endif
#if _MSC_VER >= 1400
    // Disable confusing "helpful" text message on abort, Ctrl-C
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
#ifdef WIN32
    // Enable heap terminate-on-corruption
    HeapSetInformation(nullptr, HeapEnableTerminationOnCorruption, nullptr, 0);
#endif
#ifndef WIN32
    // The process umask is set at the top of main() (util::SetOwnerOnlyUmask), so
    // that debug.log and the settings file -- both created before this point -- are
    // covered too. Setting it here would be too late for them.

    // Clean shutdown on SIGTERM and SIGINT. The daemon has already installed these at the
    // top of main(); the GUI's in-process core installs them here.
    RegisterShutdownSignalHandlers();

    // Reopen debug.log on SIGHUP
    registerSignalHandler(SIGHUP, HandleSIGHUP);

    // Ignore SIGPIPE, otherwise it will bring the daemon down if the client closes unexpectedly
    signal(SIGPIPE, SIG_IGN);
#else
    SetConsoleCtrlHandler(consoleCtrlHandler, true);
#endif

    // ********************************************************* Step 2: parameter interactions


    {
        std::string error;
        if (!PrepareConfigFile(error)) return InitError(error);
    }

    //6-10-2014: R Halford: Updating Boost version to 1.5.5 to prevent sync issues; print the boost version to verify:
    //5-04-2018: J Owens: Boost now needs to be 1.65 or higher to avoid thread sleep problems with system clock resets.
    std::string boost_version = "";
    std::ostringstream s;
    s << boost_version  << "Using Boost "
          << BOOST_VERSION / 100000     << "."  // major version
          << BOOST_VERSION / 100 % 1000 << "."  // minior version
          << BOOST_VERSION % 100                // patch level
          << "\n";

    LogPrintf("Boost Version: %s", s.str());

    nNodeLifespan = gArgs.GetArg("-addrlifespan", 7);
    fUseFastIndex = gArgs.GetBoolArg("-fastindex", false);

    nMinerSleep = gArgs.GetArg("-minersleep", 8000);

    // Cap the transaction memory pool size (#3029 Phase 4). Value is in MB.
    // Enforce a floor: a tiny (or zero/negative) cap would evict transactions as
    // fast as they arrive -- including the node's own sends -- effectively
    // disabling tx relay. Enforce a ceiling too: it keeps the byte value well
    // within a 32-bit size_t so the conversion below cannot overflow on 32-bit
    // builds (where a large value would silently wrap to a tiny, relay-breaking
    // cap). 4000 MB is far above any real need. Reject a misconfiguration rather
    // than silently clamping, so the operator sees what happened.
    static const int64_t nMaxMempoolMinMB = 5;
    static const int64_t nMaxMempoolMaxMB = 4000;
    int64_t nMaxMempoolMB = gArgs.GetArg("-maxmempool", 300);
    if (nMaxMempoolMB < nMaxMempoolMinMB || nMaxMempoolMB > nMaxMempoolMaxMB) {
        return InitError(strprintf(_("-maxmempool must be between %d and %d MB."),
                                   nMaxMempoolMinMB, nMaxMempoolMaxMB));
    }
    mempool.SetMaxSize(static_cast<size_t>(nMaxMempoolMB) * 1000 * 1000);

    nDerivationMethodIndex = 0;

    if (gArgs.GetArgs("-bind").size()) {
        // when specifying an explicit binding address, you want to listen on it
        // even when -connect or -proxy is specified
        gArgs.SoftSetBoolArg("-listen", true);
    }

    if (gArgs.GetArgs("-connect").size()) {
        // when only connecting to trusted nodes, do not seed via DNS, or listen by default
        gArgs.SoftSetBoolArg("-dnsseed", false);
        gArgs.SoftSetBoolArg("-listen", false);
    }

    if (gArgs.GetArgs("-proxy").size()) {
        // to protect privacy, do not listen by default if a proxy server is specified
        gArgs.SoftSetBoolArg("-listen", false);
    }

    if (!gArgs.GetBoolArg("-listen", true)) {
        // do not map ports or try to retrieve public IP when not listening (pointless)
        gArgs.SoftSetBoolArg("-upnp", false);
        gArgs.SoftSetBoolArg("-discover", false);
    }

    if (gArgs.GetArgs("-externalip").size()) {
        // if an explicit public IP is specified, do not try to find others
        gArgs.SoftSetBoolArg("-discover", false);
    }

    if (gArgs.GetBoolArg("-salvagewallet")) {
        // The salvage leaves the transactions out: rescan to find them
        gArgs.SoftSetBoolArg("-rescan", true);
    }

     if (gArgs.GetBoolArg("-zapwallettxes", false)) {
        // -zapwallettx implies a rescan
        gArgs.SoftSetBoolArg("-rescan", true);
    }

    // -reindex rebuilds the index from the block data files already on disk, and -loadblock adds the blocks it imports
    // to the current index as it loads them, so asking for both at once makes no sense. This is checked here, before
    // -reindex renames any block data file.
    if (gArgs.GetBoolArg("-reindex") && !gArgs.GetArgs("-loadblock").empty()) {
        return InitError(_("-reindex and -loadblock cannot be used together. -reindex rebuilds the index from the "
                           "existing block data files, and -loadblock adds the blocks it imports to the current "
                           "index. Use one or the other."));
    }

    // A bootstrap.dat in the data directory is imported in place of either, so it is refused with them here too.
    if (fs::exists(GetDataDir() / "bootstrap.dat")
        && (gArgs.GetBoolArg("-reindex") || !gArgs.GetArgs("-loadblock").empty())) {
        return InitError(_("-reindex and/or -loadblock was specified as a startup parameter and a bootstrap.dat file "
                           "was found in the data directory. This combination makes no sense. If you intend on "
                           "loading the blockchain from a bootstrap.dat, then do not specify -reindex or "
                           "-loadblock."));
    }


    // ********************************************************* Step 3: parameter-to-internal-flags

    if (gArgs.GetArg("-debug", "false") == "true")
    {
            LogPrintf("Enabling debug category VERBOSE from legacy debug.");
            LogInstance().EnableCategory(BCLog::LogFlags::VERBOSE);
    }

    // Check for -socks - as this is a privacy risk to continue, exit here
    if (gArgs.IsArgSet("-socks"))
        return InitError(_("Error: Unsupported argument -socks found. Setting SOCKS version isn't possible anymore, only SOCKS5 proxies are supported."));

    if (gArgs.IsArgSet("-timeout"))
    {
        int nNewTimeout = gArgs.GetArg("-timeout", 5000);
        if (nNewTimeout > 0 && nNewTimeout < 600000)
            SetConnectTimeout(nNewTimeout);
    }

    if (gArgs.IsArgSet("-peertimeout"))
    {
        int nNewPeerTimeout = gArgs.GetArg("-peertimeout", 45);

        if (nNewPeerTimeout <= 0)
            InitError(strprintf(_("Invalid amount for -peertimeout=<amount>: '%s'"), gArgs.GetArg("-peertimeout", "")));

        PEER_TIMEOUT = nNewPeerTimeout;
    }

    // The receive limit is never under the largest block. A lower setting is raised, and the log says so.
    if (gArgs.IsArgSet("-maxreceivebuffer")
        && gArgs.GetArg("-maxreceivebuffer", DEFAULT_MAX_RECEIVE_BUFFER) < MIN_MAX_RECEIVE_BUFFER)
    {
        LogPrintf("-maxreceivebuffer=%s is under the least the receive limit can be: %u is used",
                  gArgs.GetArg("-maxreceivebuffer", ""), MIN_MAX_RECEIVE_BUFFER);
    }

    if (gArgs.IsArgSet("-paytxfee"))
    {
        if (!ParseMoney(gArgs.GetArg("-paytxfee", ""), nTransactionFee))
            return InitError(strprintf(_("Invalid amount for -paytxfee=<amount>: '%s'"), gArgs.GetArg("-paytxfee", "")));
        if (PayTxFeeWarnsAtStartup(nTransactionFee))
            InitWarning(_("Warning: -paytxfee is set very high! This is the transaction fee you will pay if you send a transaction."));
    }

    if (gArgs.IsArgSet("-mintxfee"))
    {
        // Parse into a local: ParseMoney leaves its out-param untouched on
        // failure, so parsing straight into nMinerMinTxFee would silently keep
        // the "unset" sentinel and fall back to the default -- which is how this
        // option managed to be ignored for years.
        CAmount fee_rate = 0;

        // The fee_rate < 0 arm is defensive depth, not a reachable branch:
        // ParseMoney stops at the first non-digit (util.cpp), so a leading '-'
        // fails the parse outright and it cannot return true with a negative.
        // It is kept so the guard stays correct if ParseMoney ever learns to
        // accept a sign -- but the negative case in mining_fee_policy.py is
        // pinning the PARSE failure, not this check.
        if (!ParseMoney(gArgs.GetArg("-mintxfee", ""), fee_rate) || fee_rate < 0) {
            return InitError(strprintf(_("Invalid amount for -mintxfee=<amount>: '%s'"),
                                       gArgs.GetArg("-mintxfee", "")));
        }

        nMinerMinTxFee = fee_rate;

        if (nMinerMinTxFee > 0.25 * COIN) {
            InitWarning(_("Warning: -mintxfee is set very high! Transactions paying less than "
                          "this per KB will be left out of blocks this node stakes."));
        }
    }

    // The alert system is retired. -alertnotify is still accepted, so that a configuration file
    // that has it does not stop the node from starting, and it does nothing. Say so once here.
    if (gArgs.IsArgSet("-alertnotify")) {
        InitWarning(_("Warning: -alertnotify is set and does nothing. The alert system is retired. "
                      "Remove the setting from the configuration file or the command line."));
    }

#ifdef WIN32
    // runCommand() hands a command to the wide-character API, so it refuses one that is not
    // UTF-8 -- from a configuration file saved in a legacy code page -- and logs that each time
    // the command would have run. Say so once here, where the operator will see it.
    // GetArgs, not GetArg: -shutdownnotify runs every value it is given.
    for (const char* notify : {"-blocknotify", "-pollnotify", "-projectnotify", "-psgtnotify",
                               "-shutdownnotify", "-startupnotify", "-walletnotify"}) {
        for (const std::string& cmd : gArgs.GetArgs(notify)) {
            try {
                Utf8ToWide(cmd);
            } catch (const std::range_error&) {
                InitWarning(strprintf(_("Warning: the %s command is not valid UTF-8, so it will not be run. "
                                        "Save the configuration file as UTF-8."), notify));
            }
        }
    }
#endif

    fConfChange = gArgs.GetBoolArg("-confchange", false);
    fEnforceCanonical = gArgs.GetBoolArg("-enforcecanonical", true);

    if (gArgs.IsArgSet("-mininput"))
    {
        if (!ParseMoney(gArgs.GetArg("-mininput", ""), nMinimumInputValue))
            return InitError(strprintf(_("Invalid amount for -mininput=<amount>: '%s'"), gArgs.GetArg("-mininput", "")));
    }

    // ********************************************************* Step 4: application initialization: dir lock, daemonize, pidfile, debug log
    if (!CreatePidFile(gArgs)) {
        // Detailed error printed inside CreatePidFile().
        return false;
    }
    // Initialize internal hashing code with SSE/AVX2 optimizations. In the future we will also have ARM/NEON optimizations.
    std::string sha256_algo = SHA256AutoDetect();
    LogPrintf("Using the '%s' SHA256 implementation\n", sha256_algo);
    RandomInit();
    ECC_Start();

    // Sanity check
    if (!InitSanityCheck())
        return InitError(_("Initialization sanity check failed. Gridcoin is shutting down."));

    LogPrintf("Block version 11 hard fork configured for block %d", Params().GetConsensus().BlockV11Height);
    LogPrintf("Block version 12 hard fork configured for block %d", Params().GetConsensus().BlockV12Height);
    LogPrintf("Block version 13 hard fork configured for block %d", Params().GetConsensus().BlockV13Height);
    LogPrintf("Block version 14 hard fork configured for block %d", Params().GetConsensus().BlockV14Height);
    LogPrintf("Block version 15 hard fork configured for block %d", GetBlockV15Height());
    LogPrintf("Block version 16 hard fork configured for block %d", GetBlockV16Height());

    // A block's version rises with its height, so the v16 gate cannot come
    // before the v15 gate: between the two no block version would be valid.
    // Only an override can ask for that. Refused, not clamped, so that the node
    // that is configured wrongly is the one that says so.
    if (GetBlockV16Height() < GetBlockV15Height()) {
        return InitError(strprintf(_("-blockv16height (%d) must not be below -blockv15height (%d)."),
                                   GetBlockV16Height(), GetBlockV15Height()));
    }

    // Same rationale as the heights above and the retention below: this value is
    // consensus-affecting and carries a hidden regtest override, so a
    // node running a different effective value from its peers would otherwise
    // have nothing in the log to show it during incident diagnosis.
    LogPrintf("MESSAGE contracts disabled from block %d", GetMessageContractDisableHeight());

    // Surface the effective POOL PENDING/OPEN retention so a regtest
    // -pendingpoolretention override is visible in the log and an accidental
    // mismatch across nodes is diagnosable (the value is consensus-affecting).
    LogPrintf("POOL pending/open retention configured at %d blocks", GetPendingPoolRetention());

    // The hidden consensus overrides apply only on regtest, so on mainnet and
    // testnet the heights logged here are the chainparams ones. Say why when an
    // override was set anyway.
    if (!ConsensusOverridesAllowed()) {
        for (const char* arg : CONSENSUS_OVERRIDE_ARGS) {
            if (gArgs.IsArgSet(arg)) {
                LogPrintf("WARNING: %s is ignored on this network: consensus overrides apply only on regtest", arg);
            }
        }
    }

    // Same rationale for the AutoGreylist activation heights: all four are
    // consensus-affecting, all four carry hidden regtest overrides, and
    // none of them was previously surfaced -- so a node running a different
    // effective value from its peers had nothing in the log to show it.
    {
        // No gArgs override for the audit height: unlike its three siblings it has no hidden
        // argument and IsAutoGreylistAuditEnabled() consults only the consensus value (the
        // gate is already crossed on mainnet and testnet, so an override would be a pure
        // footgun). Reading a nonexistent override here would log a value consensus ignores.
        const int64_t audit_height = Params().GetConsensus().AutoGreylistAuditHeight;
        // Through GetConsensusOverride(), so the logged and ordering-checked values are the
        // ones consensus uses, which are the chainparams values where overrides do not apply.
        const int64_t deep_copy_height = GetConsensusOverride("-autogreylistdeepcopyheight",
                                                              Params().GetConsensus().AutoGreylistDeepCopyHeight);
        const int64_t total_credit_fix_height = GetConsensusOverride("-autogreylisttotalcreditfixheight",
                                                                     Params().GetConsensus().AutoGreylistTotalCreditFixHeight);
        const int64_t redesign_height = GetConsensusOverride("-autogreylistredesignheight",
                                                             Params().GetConsensus().AutoGreylistRedesignHeight);

        LogPrintf("AutoGreylist audit configured for block %" PRId64, audit_height);
        LogPrintf("AutoGreylist deep-copy configured for block %" PRId64, deep_copy_height);
        LogPrintf("AutoGreylist total-credit fix configured for block %" PRId64, total_credit_fix_height);
        LogPrintf("AutoGreylist redesign configured for block %" PRId64, redesign_height);

        // Enforce the ordering the Consensus::Params comment documents, rather than
        // relying on it being followed. Before the deep-copy gate the Snapshot overlay
        // writes through to the registry and only ever promotes to AUTO_GREYLISTED --
        // there is no demotion arm -- so a project greylisted while the redesign is
        // active but deep-copy is not cannot heal.
        //
        // Refused rather than silently clamped to the deep-copy height. Clamping would
        // make the effective redesign height a function of BOTH values, so two nodes
        // configuring the redesign identically but the deep-copy differently would then
        // disagree about the redesign gate as well -- turning one misconfiguration into
        // two divergences, silently. Refusing to start surfaces it on the node that is
        // actually wrong.
        if (redesign_height < deep_copy_height) {
            return InitError(strprintf(_("-autogreylistredesignheight (%d) must not be below "
                                         "-autogreylistdeepcopyheight (%d). Activating the AutoGreylist "
                                         "redesign before the deep-copy gate leaves a spuriously greylisted "
                                         "project unable to recover."),
                                       redesign_height, deep_copy_height));
        }
    }

    fs::path datadir = GetDataDir();

    // GetDataDirPath returns an empty path when the data directory cannot be accessed or
    // created (e.g. wrong permissions, or a -datadir this user cannot read). It no longer
    // throws, so guard here rather than proceed with an empty path -- DirIsWritable("")
    // and LockDirectory("") would otherwise silently operate in the current working
    // directory, seeding a fresh datadir/wallet in the wrong place.
    if (datadir.empty()) {
        return InitError(_("Cannot access the data directory; check that it exists and that you have permission to read and write it."));
    }

    // Refuse to run when the DEFAULT data directory lands on a temporary
    // filesystem. That combination is never deliberate -- it is what the sandbox
    // fallback used to produce -- and proceeding writes the chain and the wallet
    // into RAM, where they are lost, along with this log, when that filesystem is
    // cleared.
    //
    // Deliberately scoped to the default. An operator who passes -datadir
    // pointing at tmpfs has chosen it, and both test harnesses do exactly that:
    // the unit fixture and the functional framework each set -datadir, sometimes
    // beneath a /tmp that is tmpfs on the host distribution. That case runs, and
    // is reported here in debug.log rather than on stderr (see InitLogging). An
    // empty -datadir is not that case: it resolves to the default directory.
    if (fsbridge::IsVolatileFilesystem(datadir)) {
        if (DataDirIsDefault()) {
            return InitError(_("The default data directory is on a temporary filesystem, so the "
                               "block chain and wallet would be lost when the program exits. Pass "
                               "-datadir with a location on persistent storage."));
        }

        LogPrintf("WARNING: %s: the data directory %s is on a temporary filesystem (tmpfs/ramfs). "
                  "The block chain and the wallet stored there are lost when that filesystem is "
                  "cleared: on reboot at the latest, and on exit inside a sandbox such as Flatpak.",
                  __func__, fsbridge::LongPathString(datadir));
    }


    fs::path walletFileName = gArgs.GetArg("-wallet", "wallet.dat");

    LogPrintf("INFO %s: DataDir = %s.", __func__, fsbridge::LongPathString(datadir));

    // WalletFileName must be a plain filename without a directory
    if (walletFileName != walletFileName.filename())
        return InitError(strprintf(_("Wallet %s resides outside data directory %s."), walletFileName.string(), fsbridge::LongPathString(datadir)));

    // Make sure only a single Bitcoin process is using the data directory.
    if (!DirIsWritable(datadir)) {
        return InitError(strprintf(_("Cannot write to data directory '%s'; check permissions."), fsbridge::LongPathString(datadir)));
    }
    if (!LockDirectory(datadir, ".lock", false)) {
        return InitError(strprintf(_("Cannot obtain a lock on data directory %s. %s is probably already running."), fsbridge::LongPathString(datadir), PACKAGE_NAME));
    }

    // A core that stopped during a transfer left its snapshots behind. With the
    // lock held, no transfer of this process has begun yet.
    wallet::CleanTransferDir();

    // Open the RPC listener now, while this process alone holds the datadir, rather than after
    // the long initialisation: another local account cannot take the port in the meantime. Until
    // initialisation finishes the server answers warmup to every method except stop.
    const bool fStartRPC = gArgs.GetBoolArg("-server", false);
    LogPrintf("init: -server=%d, %s RPC server", fStartRPC, fStartRPC ? "starting" : "skipping");
    if (fStartRPC) StartRPCThreads();

    // Existing wallet files and directories are never re-moded here: their permissions (on
    // Windows, their access lists) belong to the operator, who may have widened them on purpose.
    // Say which ones give other accounts access, and how to change that.
    for (const fsmodes::ModeFinding& finding : CheckDataDirFiles(datadir, LogInstance().m_file_path)) {
        LogPrintf("%s", finding.message);
    }

    // Automatic backups fail late, in the scheduler, when the backup directory cannot be written.
    if (GRC::BackupsEnabled()) {
        const fs::path backup_dir = GRC::GetBackupPath();

        if (const std::optional<std::string> text =
                fsmodes::BackupDirWarning(backup_dir, fsmodes::CheckBackupDir(backup_dir))) {
            LogPrintf("WARNING: %s", *text);
            InitWarning(*text);
        }
    }

#ifdef WIN32
    // Until the bundled Berkeley DB was built with UNICODE (src/bdb53/CMakeLists.txt), it read the
    // UTF-8 of a wallet name in the system code page and created the file under that reading: on
    // code page 1252 an e-diaeresis (UTF-8 C3 AB) became an A-tilde and a guillemet. Now it opens
    // the name itself, so it would create a new, empty wallet beside the old one. Refuse instead,
    // and say which file to rename. The ANSI API read the name with the system code page, as
    // MultiByteToWideChar(CP_ACP) does.
    if (const std::string name = walletFileName.string();
            std::any_of(name.begin(), name.end(), [](unsigned char c) { return c >= 0x80; })
            && !fs::exists(datadir / walletFileName)) {
        const int name_len = static_cast<int>(name.size());
        const int len = MultiByteToWideChar(CP_ACP, 0, name.data(), name_len, nullptr, 0);
        if (len > 0) {
            std::wstring legacy_name(static_cast<size_t>(len), L'\0');
            MultiByteToWideChar(CP_ACP, 0, name.data(), name_len, legacy_name.data(), len);
            const fs::path legacy = datadir / legacy_name;
            if (fs::exists(legacy)) {
                return InitError(strprintf(_("Wallet %s was created by an earlier version under the name %s. "
                                             "Rename that file in %s to %s, then start again."),
                                           name, legacy.filename().string(), fsbridge::LongPathString(datadir),
                                           name));
            }
        }
    }
#endif

    #if defined OPENSSL_VERSION
        LogPrintf("Using OpenSSL version %s\n", OpenSSL_version(OPENSSL_VERSION));
    #elif defined LIBRESSL_VERSION_TEXT
        LogPrintf("Using %s\n", LIBRESSL_VERSION_TEXT);
    #endif

    std::ostringstream strErrors;

    // The cripple exists to keep a non-release binary from staking or spending on
    // the live money chain. It was written when there were two networks, where
    // !OnTestnet() did mean mainnet; regtest arrived later and inherited the
    // mainnet branch by accident. Regtest is further from the live chain than
    // testnet is -- private, local, and unreachable from the real networks -- so
    // if testnet is exempt then regtest must be. Ask the question the mechanism
    // actually means: is this the live money chain.
    SetDevbuildCripple(false);
    if ((CLIENT_VERSION_BUILD != 0) && OnMainnet())
    {
        SetDevbuildCripple(true);
        if ((gArgs.GetArg("-devbuild", "") == "override"))
        {
            LogInstance().EnableCategory(BCLog::LogFlags::VERBOSE);
            SetDevbuildCripple(false);
            LogPrintf("WARNING: Running a non-release build on mainnet in override mode!\n"
                      "VERBOSE logging is enabled.");
        }
        else
        {
            LogPrintf("WARNING: Running a non-release build on mainnet!\n"
                      "Staking and sending transactions will be disabled.");
        }
    }

    // ********************************************************* Step 5: verify database integrity

    uiInterface.InitMessage(_("Verifying database integrity..."));

    g_timer.LogTimer("init", true);
    g_timer.GetTimes("Starting verify of database integrity", "init");

    if (RegtestWalletInMemory()) {
        if (!bitdb.IsMock()) bitdb.MakeMock();
    } else if (!bitdb.Open(GetDataDir()))
    {
         string msg = strprintf(_("Error initializing database environment %s!"
                                 " To recover, BACKUP THAT DIRECTORY, then remove"
                                 " everything from it except for wallet.dat."), fsbridge::LongPathString(datadir));
        return InitError(msg);
    }


    // Said when no key of the wallet file can be recovered. The file is then still in place
    // under its name, so every later start meets it again and says the same.
    const std::string wallet_unreadable = strprintf(
        _("%s cannot be read, and no key could be recovered from it. It is not removed. Restore the wallet "
          "from a backup, or move the file away to start with a new wallet."),
        walletFileName.string());

    // Whether this start salvaged the wallet file. The keys a salvage could not keep are said
    // at the start that salvaged, and stand as a warning from then on.
    bool salvaged = false;

    // A regtest wallet in memory reads no file. A wallet file in its data directory, from a run
    // with -diskwallet, is left alone: the in-memory environment would look for its name in
    // the working directory.
    if (RegtestWalletInMemory() && fs::exists(GetDataDir() / walletFileName))
    {
        LogPrintf("regtest: %s is not used, because the wallet is in memory (no -diskwallet)", walletFileName.string());
    }
    else if (fs::exists(GetDataDir() / walletFileName))
    {
        // The verify comes before a salvage on request. It resets the log sequence numbers of
        // a file from another database environment, without which a salvage reads nothing.
        CDBEnv::VerifyResult r = bitdb.Verify(walletFileName.string(), CWalletDB::RecoverDamaged);
        if (r == CDBEnv::RECOVER_FAIL)
            return InitError(wallet_unreadable);

        if (r == CDBEnv::RECOVER_OK)
        {
            string msg = strprintf(_("Warning: wallet.dat corrupt, data salvaged!"
                                     " Original wallet.dat saved as wallet.{timestamp}.bak in %s; if"
                                     " your balance or transactions are incorrect you should"
                                     " restore from a backup."), fsbridge::LongPathString(datadir));
            InitWarning(msg);
            salvaged = true;
        }
        else if (gArgs.GetBoolArg("-salvagewallet"))
        {
            // The file verifies and a salvage is asked for. A file that did not verify was
            // salvaged just now.
            if (!CWalletDB::Recover(bitdb, walletFileName.string(), /*damaged=*/false))
                return InitError(wallet_unreadable);
            salvaged = true;
        }
    }

    g_timer.GetTimes("Finished verifying database integrity", "init");

    // ********************************************************* Step 6: network initialization

    if (gArgs.GetArgs("-onlynet").size()) {
        std::set<enum Network> nets;
        for (auto const& snet : gArgs.GetArgs("-onlynet"))
        {
            enum Network net = ParseNetwork(snet);
            if (net == NET_UNROUTABLE)
                return InitError(strprintf(_("Unknown network specified in -onlynet: '%s'"), snet));
            nets.insert(net);
        }
        for (int n = 0; n < NET_MAX; n++) {
            enum Network net = (enum Network)n;
            if (!nets.count(net))
                SetReachable(net, false);
        }
    }

    CService addrProxy;
    bool fProxy = false;
    if (gArgs.IsArgSet("-proxy")) {
        addrProxy = LookupNumeric(gArgs.GetArg("-proxy", "").c_str(), 9050);
        if (!addrProxy.IsValid())
            return InitError(strprintf(_("Invalid -proxy address: '%s'"), gArgs.GetArg("-proxy", "")));

        if (!IsLimited(NET_IPV4))
            SetProxy(NET_IPV4, addrProxy);
        if (!IsLimited(NET_IPV6))
            SetProxy(NET_IPV6, addrProxy);
        SetNameProxy(addrProxy);
        fProxy = true;
    }

    // -tor can override normal proxy, -notor disables Tor entirely
    if (gArgs.IsArgSet("-tor")) {
        CService addrOnion;

        // If -tor is specified without any argument, and proxy was specified, then override proxy with tor
        // at same address and port.
        if (gArgs.GetArg("-tor", "") == "") {
            if (fProxy) {
                addrOnion = addrProxy;
            }
        } else {
            addrOnion = CService(LookupNumeric(gArgs.GetArg("-tor", "").c_str(), 9050));
        }

        if (!addrOnion.IsValid()) {
            return InitError(strprintf(_("Invalid -tor address: '%s'"), gArgs.GetArg("-tor", gArgs.GetArg("-proxy", ""))));
        }
        SetProxy(NET_TOR, addrOnion);
        SetReachable(NET_TOR, true);
    }

    // see Step 2: parameter interactions for more information about these
    SetListenDisabled(!gArgs.GetBoolArg("-listen", true));
    fDiscover = gArgs.GetBoolArg("-discover", true);
    SetNameLookup(gArgs.GetBoolArg("-dns", true));

    bool fBound = false;
    if (!IsListenDisabled())
    {
        std::string strError;
        if (gArgs.GetArgs("-bind").size()) {
            for (auto const& strBind : gArgs.GetArgs("-bind"))
            {
                CService addrBind;
                if (!Lookup(strBind.c_str(), addrBind, GetListenPort(), false))
                    return InitError(strprintf(_("Cannot resolve -bind address: '%s'"), strBind));
                fBound |= Bind(addrBind);
            }
        } else {
            struct in_addr inaddr_any;
            inaddr_any.s_addr = INADDR_ANY;
            if (!IsLimited(NET_IPV6))
                fBound |= Bind(CService(in6addr_any, GetListenPort()), false);
            if (!IsLimited(NET_IPV4))
                fBound |= Bind(CService(inaddr_any, GetListenPort()), !fBound);
        }
        if (!fBound)
            return InitError(_("Failed to listen on any port. Use -listen=0 if you want this."));
    }

    if (gArgs.GetArgs("-externalip").size())
    {
        for (auto const& strAddr : gArgs.GetArgs("-externalip"))
        {
            CService addrLocal;
            if (Lookup(strAddr.c_str(), addrLocal, GetListenPort(), GetNameLookup()) && addrLocal.IsValid())
                AddLocal(addrLocal, LOCAL_MANUAL);
            else
                return InitError(strprintf(_("Cannot resolve -externalip address: '%s'"), strAddr));
        }
    }

    if (gArgs.IsArgSet("-reservebalance")) // ppcoin: reserve balance amount
    {
        if (!ParseMoney(gArgs.GetArg("-reservebalance", ""), nReserveBalance))
        {
            InitError(_("Invalid amount for -reservebalance=<amount>"));
            return false;
        }
    }

    for (auto const& strDest : gArgs.GetArgs("-seednode"))
    {
        AddOneShot(strDest);
    }

    g_timer.GetTimes("Finished initializing network", "init");

    // ********************************************************* Step 7: load blockchain

    if (RegtestWalletInMemory()) {
        if (!bitdb.IsMock()) bitdb.MakeMock();
    } else if (!bitdb.Open(GetDataDir()))
    {
        string msg = strprintf(_("Error initializing database environment %s!"
                                 " To recover, BACKUP THAT DIRECTORY, then remove"
                                 " everything from it except for wallet.dat."), fsbridge::LongPathString(datadir));
        return InitError(msg);
    }

    if (gArgs.GetBoolArg("-loadblockindextest"))
    {
        CTxDB txdb("r");
        {
            // CTxDB::LoadBlockIndex is EXCLUSIVE_LOCKS_REQUIRED(cs_main) because
            // it populates mapBlockIndex / pindexBest / hashBestChain. At
            // init-time the lock is uncontended, but acquiring it documents
            // the contract and satisfies the analyzer. The free LoadBlockIndex()
            // below takes cs_main internally and does not need this wrapper.
            LOCK(cs_main);
            txdb.LoadBlockIndex();
        }
        {
            LOCK(cs_main);
            PrintBlockTree();
        }
        return false;
    }

    // The block data files that Step 10 imports, in order: those a -reindex sets aside, or those given by -loadblock.
    std::vector<std::pair<fs::path, uintmax_t>> block_data_files_to_load;

    // If -reindex argument passed at startup, then remove existing txleveldb and accrual directories and renaming the
    // existing block data files from blk*.dat to blk*.dat.orig to prepare for reloading index from block data files.
    // This is the first half of reindex. The second half is below in the import blocks section.
    if (gArgs.GetBoolArg("-reindex")) {
        // A stop requested before the block data files are renamed ends the start here,
        // so it does not leave a reindex half begun.
        if (ShutdownRequested()) {
            LogPrintf("Shutdown requested. Exiting.");
            return false;
        }

        uiInterface.InitMessage(_("Resetting block chain index to prepare for reindexing..."));

        if (!GRC::Upgrade::ResetBlockchainData(false) || !GRC::Upgrade::MoveBlockDataFiles(block_data_files_to_load)) {
            return false;
        }
    }

    uiInterface.InitMessage(_("Loading block index..."));
    LogPrintf("Loading block index...");
    bool block_index_loaded = false;
    std::string load_error = _("see debug.log for the cause");
    {
        sdnotify::ScopedStartupHeartbeat heartbeat("Loading block index");
        try {
            block_index_loaded = LoadBlockIndex();
        } catch (const std::exception& e) {
            load_error = AsciiWhat(e);
            LogPrintf("ERROR: %s: loading the block index failed: %s", __func__, load_error);
        }
    }
    if (!block_index_loaded && !ShutdownRequested())
        return InitError(strprintf(_("The block index database could not be loaded: %s. Start Gridcoin again. If the "
                                     "error comes back, restart with -reindex to rebuild the database from the block "
                                     "files."), load_error));

    // as LoadBlockIndex can take several minutes, it's possible the user
    // requested to kill bitcoin-qt during the last operation. If so, exit.
    // As the program has not fully started yet, Shutdown() is possibly overkill.
    if (ShutdownRequested())
    {
        LogPrintf("Shutdown requested. Exiting.");
        return false;
    }

    g_timer.GetTimes("Finished loading block chain", "init");

    if (gArgs.GetBoolArg("-printblockindex") || gArgs.GetBoolArg("-printblocktree"))
    {
        LOCK(cs_main);
        PrintBlockTree();
        return false;
    }

    if (gArgs.IsArgSet("-printblock"))
    {
        LOCK(cs_main); // init-time iteration of mapBlockIndex; lock uncontended here but
                       // required by Phase 1 thread-safety annotations.
        string strMatch = gArgs.GetArg("-printblock", "");
        int nFound = 0;
        for (BlockMap::iterator mi = mapBlockIndex.begin(); mi != mapBlockIndex.end(); ++mi)
        {
            uint256 hash = mi->first;
            if (strncmp(hash.ToString().c_str(), strMatch.c_str(), strMatch.size()) == 0)
            {
                CBlockIndex* pindex = mi->second;
                CBlock block;
                ReadBlockFromDisk(block, pindex, Params().GetConsensus());
                block.print();
                LogPrintf("");
                nFound++;
            }
        }
        if (nFound == 0)
            LogPrintf("No blocks matching %s were found", strMatch);
        return false;
    }

    // The block data files to import are checked here, before the wallet loads, so that a refused import changes
    // nothing. Step 2 refuses -reindex together with -loadblock or a bootstrap.dat, and a bootstrap.dat together with
    // -loadblock, so the first file to import, if there is one, is the bootstrap.dat or the first -loadblock file.
    fs::path first_import_file;

    if (fs::exists(GetDataDir() / "bootstrap.dat")) {
        first_import_file = GetDataDir() / "bootstrap.dat";
    } else if (gArgs.GetArgs("-loadblock").size()) {
        // Note that it does not make any sense to load a specified block data file that is of the form blk*.dat,
        // because those are reserved for the permanent block data files of the wallet to which the import is going.
        // The only difference really between this and the reindex is that we do not need to rename the input files
        // to .orig.
        for (const auto& strFile : gArgs.GetArgs("-loadblock")) {
            // Check it ends with .dat and starts with blk
            if (strFile.substr(0, 3) == "blk" && strFile.substr(strFile.length() - 4, 4) == ".dat") {
                return error("%s: a -loadblock argument was provided with a filename of the form blk*.dat "
                             "that is reserved for the permanent wallet block data files. This does not make "
                             "any sense. If your intent is to reindex the existing block data files, use "
                             "-reindex instead.", __func__);
            }

            fs::path file = GetDataDir() / strFile;
            uintmax_t file_size = 0;

            try {
                file_size = fs::file_size(file);
            } catch (fs::filesystem_error &ex) {
                return error("%s: The file %s specified by a -loadblock argument cannot be accessed. Please check the "
                             "file or directory permissions.", __func__, file.filename().string());
            }

            block_data_files_to_load.push_back(std::make_pair(file, file_size));
        }

        first_import_file = block_data_files_to_load.front().first;
    }

    // A chain can be imported in a series of starts, each adding to the index the ones before it built. The first of
    // the series starts at the genesis block, and must start on an index that holds only genesis: on one that holds
    // more, the blocks already there would stay in it whether the import reaches them or not. -resetblockchaindata in
    // the same start resets the index before this point.
    CBlock first_block;
    if (!first_import_file.empty() && ReadFirstExternalBlock(first_import_file, first_block)) {
        LOCK(cs_main);

        if (pindexGenesisBlock && first_block.GetHash(true) == pindexGenesisBlock->GetBlockHash()
            && mapBlockIndex.size() > 1) {
            return InitError(strprintf(_("The block import file %s starts at the genesis block, but the block index "
                                         "already holds more than the genesis block, and those blocks would stay in "
                                         "it. To import the chain from the genesis block, add -resetblockchaindata, "
                                         "which removes the existing blockchain data first. To keep the current chain, "
                                         "do not import this file. A file that starts after the genesis block adds to "
                                         "the current chain."),
                                       first_import_file.filename().string()));
        }
    }

    // ********************************************************* Step 7.5: Phase 2 chain-coherence recovery
    //
    // Phase 1 of #2865 (PR #2939) established the invariant that the on-disk
    // LevelDB block index never references blk*.dat data that has not been
    // fsynced. Phase 2 is the recovery code that consumes that invariant on
    // startup: walk the chain backward from pindexBest, hash-verify each
    // block's on-disk data against its index hash, and if a mismatch is
    // found (Scenario C from #2865), abandon-rewind to the last consistent
    // block, reset the beacon registry if the rewind crossed an SB boundary,
    // clamp the registry bookmarks to that block, and let P2P sync re-supply
    // the missing blocks normally.
    //
    // Hook position is deliberate: AFTER LoadBlockIndex (pindexBest is
    // populated and we can walk the chain), AFTER the -printblock* early
    // exits (those debug-introspection paths should see the as-is state),
    // BEFORE Step 8 wallet load and the subsequent wallet rescan (which
    // would otherwise rescan to a tip that's about to change), and BEFORE
    // Step 9 GRC::Initialize / InitializeContracts (so the registries
    // have not yet loaded their LevelDB state -- this is what lets us
    // safely Reset() the beacon registry without invalidating any in-memory
    // state). See doc/block_corruption_recovery_design.md.
    // A message of its own, so that this step has its own start timeout extension
    // rather than what is left of the block index load's.
    uiInterface.InitMessage(_("Checking block files..."));
    LogPrintf("Checking block files...");
    {
        LOCK(cs_main);
        if (!GRC::RunStartupCoherenceRecovery()) {
            return InitError(_("Block file corruption detected and automatic recovery failed. "
                               "Please restart with -reindex to rebuild the chain state."));
        }
    }

    // ********************************************************* Step 8: load wallet

    uiInterface.InitMessage(_("Loading wallet..."));
    LogPrintf("Loading wallet...");
    bool fFirstRun = true;
    pwalletMain = new CWallet(walletFileName.string());

    // A wallet that does not load stops the start here, before the rescan and the rest of the
    // start write to its file. An exception in this step stops it the same way, with its message.
    try {
        DBErrors nLoadWalletRet = pwalletMain->LoadWallet(fFirstRun);
        if (nLoadWalletRet != DB_LOAD_OK)
        {
            if (nLoadWalletRet == DB_CORRUPT)
                return InitError(strprintf(_("%s is damaged and cannot be loaded. Start with -salvagewallet to "
                                             "recover what can be read from it, or restore the wallet from a backup. "
                                             "The debug log says what could not be read."),
                                           walletFileName.string()));
            else if (nLoadWalletRet == DB_NONCRITICAL_ERROR)
            {
                // Key records that cannot be read are reported below, after what can be made
                // again from the seeds is made.
                bool key_records_unread;
                {
                    LOCK(pwalletMain->cs_wallet);
                    key_records_unread = pwalletMain->UnreadableKeyRecords() > 0;
                }
                if (!key_records_unread) {
                    string msg(_("Warning: error reading wallet.dat! All keys read correctly, but transaction data"
                                 " or address book entries might be missing or incorrect."));
                    InitWarning(msg);
                }
            }
            else if (nLoadWalletRet == DB_TOO_NEW)
                return InitError(_("Error loading wallet.dat: Wallet requires newer version of Gridcoin"));
            else if (nLoadWalletRet == DB_NEED_REWRITE)
            {
                strErrors << _("Wallet needed to be rewritten: restart Gridcoin to complete") << "\n";
                LogPrintf("%s", strErrors.str());
                return InitError(strErrors.str());
            }
            else
                return InitError(_("Error loading wallet.dat"));
        }

        if (fFirstRun)
        {
            // So Clang doesn't complain, even though we are really essentially single-threaded here.
            LOCK(pwalletMain->cs_wallet);

            pwalletMain->SetMinVersion(wallet::FEATURE_LATEST);

            // generate a new master key
            CPubKey masterPubKey = pwalletMain->GenerateNewHDMasterKey();
            if (!pwalletMain->SetHDMasterKey(masterPubKey))
                throw std::runtime_error(std::string(__func__) + ": Storing master key failed");
        }
        else if (nLoadWalletRet == DB_LOAD_OK || nLoadWalletRet == DB_NONCRITICAL_ERROR)
        {
            LOCK(pwalletMain->cs_wallet);

            // No passphrase opens an encrypted key without the master key record, which a salvage
            // of a damaged file can lose. The wallet loads, so its addresses can be seen. The
            // warning stands, since every unlock is refused, and the GUI shows it there.
            if (pwalletMain->IsCrypted() && pwalletMain->mapMasterKeys.empty()) {
                const std::string no_master_key = strprintf(_("%s holds encrypted keys and no master key record, so "
                                                              "no passphrase can open them. Restore the wallet from "
                                                              "a backup."), walletFileName.string());
                InitWarning(no_master_key);
                CWallet::AddMiscWarning(no_master_key);
            }

            // Key data that names an HD seed in a wallet with no HD chain means the HD chain record
            // is gone, or could not be read. The keys load, and the keys the wallet makes from now
            // on are random, not made from the seed, so no backup of the seed or of its seed
            // phrase holds them. The warning stands until SetHDMasterKey() gives the wallet an HD
            // chain again.
            if (!pwalletMain->IsHDEnabled()
                && std::any_of(pwalletMain->mapKeyMetadata.begin(), pwalletMain->mapKeyMetadata.end(),
                               [](const auto& entry) { return !entry.second.hdMasterKeyID.IsNull(); })) {
                const std::string no_hd_chain = CWallet::NoHDChainWarning(walletFileName.string());
                InitWarning(no_hd_chain);
                CWallet::AddMiscWarning(no_hd_chain);
            }

            // The keys of an unencrypted wallet are open here, and what can be made again from its
            // seeds is made now: a key whose record could not be read, a child the file lost, and
            // a lost seed from the seed phrase record. An encrypted one does this at its first
            // full unlock, and the start after it scans the chain. A key made again here may have
            // been paid while the wallet did not hold it, so this start scans the chain.
            if (!pwalletMain->IsCrypted()) {
                const CWallet::SeedRepair repair = pwalletMain->RepairFromSeeds();
                if (repair.needs_scan) {
                    // The best block records go first. A scan that does not finish, or a start
                    // with -rescan=0, then leaves the scan to the next start, as a start without
                    // them does; the scan's end writes them again.
                    CWalletDB(walletFileName.string()).EraseBestBlock();
                    gArgs.SoftSetBoolArg("-rescan", true);
                }
            }

            // The key records that still cannot be read. An unencrypted wallet keeps a standing
            // warning for them; an encrypted one gets it at its unlock, after its own repair.
            if (pwalletMain->UnreadableKeyRecords() > 0) {
                InitWarning(strprintf(_("Some key records of %s cannot be read. Their keys are set aside, and "
                                        "getwalletinfo lists their addresses. The other keys loaded."),
                                      walletFileName.string()));
                if (!pwalletMain->IsCrypted()) {
                    CWallet::AddMiscWarning(_("Some wallet key records cannot be read, and their keys are set "
                                              "aside. getwalletinfo lists their addresses."));
                }
            }

            // A salvage that could not read the record of the HD seed leaves a wallet that cannot
            // make a key. An unencrypted one gets a new seed here and keeps the keys it has. An
            // encrypted one is locked here, and gets it at its first full unlock.
            if (const std::optional<std::string> warning = pwalletMain->ReplaceUnheldHDSeed()) {
                InitWarning(*warning);
            }

            // A default key that the wallet does not hold is replaced below, and its record is
            // the last that names it. The wallet keeps key data for it first.
            if (pwalletMain->vchDefaultKey.IsValid()) {
                pwalletMain->RememberLostKey(pwalletMain->vchDefaultKey);
            }

            // The keys the wallet knows of and cannot use, once the repair of an unencrypted
            // wallet has made again what it could. The warning stands while there are any; the
            // start that salvaged the file says it on the console and the screen as well. An
            // encrypted wallet names them at a full unlock, after its own repair.
            if (!pwalletMain->IsCrypted()) {
                const std::optional<std::string> warning = pwalletMain->NoteLostKeys();
                if (warning && salvaged) {
                    InitWarning(*warning);
                }
            }
        }

        // A wallet that loaded without a default key takes one from the key pool. A new wallet has
        // none yet, and neither has a wallet that -salvagewallet wrote, which holds its keys and no
        // default key. Nor has one whose default key's record could not be read. While the pool is
        // empty and no key can be made, as in a locked wallet, the wallet stays without one, and the
        // next start tries again.
        if (nLoadWalletRet == DB_LOAD_OK || nLoadWalletRet == DB_NONCRITICAL_ERROR)
        {
            LOCK(pwalletMain->cs_wallet);

            if (!pwalletMain->vchDefaultKey.IsValid() || !pwalletMain->HaveKey(pwalletMain->vchDefaultKey.GetID())) {
                CPubKey newDefaultKey;
                if (pwalletMain->GetKeyFromPool(newDefaultKey, false)) {
                    pwalletMain->SetDefaultKey(newDefaultKey);
                    if (!pwalletMain->SetAddressBookName(pwalletMain->vchDefaultKey.GetID(), ""))
                        strErrors << _("Cannot write default address") << "\n";
                }
            }
        }

        if (Params().IsMockableChain()) {
            PlantRegtestPremineKey(pwalletMain);
        }
    } catch (const std::exception& e) {
        return InitError(strprintf(_("%s could not be loaded: %s"), walletFileName.string(), e.what()));
    }

    LogPrintf("%s", strErrors.str());

    g_timer.GetTimes("Finished loading wallet file", "init");

    // Zap wallet transactions if specified as a command line argument.
    if (gArgs.GetBoolArg("-zapwallettxes", false))
    {
        std::vector<CWalletTx> vWtx;

        LogPrintf("Zapping wallet transactions.");

        DBErrors nZapWalletTxRet = pwalletMain->ZapWalletTx(vWtx);

        LogPrintf("%u transactions zapped.", vWtx.size());

        if (nZapWalletTxRet != DBErrors::DB_LOAD_OK)
        {
            strErrors << _("Error loading %s: Wallet corrupted") << walletFileName.string() << "\n";
        }
    }

    // Init-time wallet rescan + GRC::Initialize reads pindexBest /
    // pindexGenesisBlock / mapBlockIndex; take cs_main for the whole block
    // (uncontended at init, required by Phase 1 thread-safety annotations).
    LOCK(cs_main);

    CBlockIndex *pindexRescan = pindexBest;
    bool mrc_request_correction_scan_complete = false;

    if (gArgs.GetBoolArg("-rescan"))
        pindexRescan = pindexGenesisBlock;
    else
    {
        CWalletDB walletdb(walletFileName.string());

        // A wallet with no record of the best block it has seen has seen nothing, and scans
        // from the start. A wallet that a salvage wrote is one, and so is a new wallet. The
        // scan passes over every block older than the wallet's first key, so a new wallet goes
        // straight to the tip and a wallet without key creation times reads the whole chain.
        CBlockLocator locator;
        if (walletdb.ReadBestBlock(locator)) {
            pindexRescan = locator.GetBlockIndex();
        } else {
            pindexRescan = pindexGenesisBlock;
        }

        walletdb.ReadAttribute("mrc_request_correction_scan_complete", mrc_request_correction_scan_complete);
    }

    // If rescan is NOT specified and mrc_request_correction_scan_complete is false and the wallet best height
    // is greater than the V12 height, where MRC requests became possible, then perform a correction rescan for
    // MRC requests from the BlockV12Height block to the wallet best height - 1. From the wallet best height to
    // the block chain height will be handled by the normal rescan block below.
    // -rescanmrcrequests can be specified as a startup parameter regardless of the state of the
    // mrc_request_correction_scan_complete flag.
    if (!gArgs.GetBoolArg("-rescan")
            && (!mrc_request_correction_scan_complete || gArgs.GetBoolArg("-rescanmrcrequests"))
            && pindexRescan->nHeight > Params().GetConsensus().BlockV12Height) {
        CBlockIndex *pindexMRCRequestRescan = GRC::BlockFinder::FindByHeight(Params().GetConsensus().BlockV12Height);
        uiInterface.InitMessage(_("Rescanning for MRC requests..."));
        LogPrintf("INFO: %s: Rescanning from block height %i to %i for missing MRC request transactions",
                 __func__, pindexMRCRequestRescan->nHeight, pindexRescan->nHeight - 1);

        g_timer.GetTimes("mrc request correction scan start", "init");

        int mrc_requests_added = 0;

        {
            // The scan's height is its progress: the start timeout is extended while it
            // advances, with no cap, and no longer once it stalls.
            std::atomic<int> scanned_height{-1};
            sdnotify::ScopedStartupHeartbeat heartbeat(
                "Rescanning", [&scanned_height] { return scanned_height.load(std::memory_order_relaxed); });
            pwalletMain->ScanForMRCRequests(pindexMRCRequestRescan, pindexRescan, true, &scanned_height);
        }

        LogPrintf("INFO: %u: %i missing MRC request transactions added to wallet.",
                  __func__, mrc_requests_added);

        g_timer.GetTimes("mrc request correction scan complete", "init");

        CWalletDB walletdb(walletFileName.string());
        mrc_request_correction_scan_complete = true;
        if (!walletdb.WriteAttribute("mrc_request_correction_scan_complete", mrc_request_correction_scan_complete)) {
            error("%s: Unable to update mrc request correction scan attribute in wallet db.", __func__);
        }

        // The scan ran to its end and is recorded as done; a stop requested during it
        // ends the start now rather than after the rest of initialisation.
        if (ShutdownRequested()) {
            LogPrintf("Shutdown requested. Exiting.");
            return false;
        }
    }

    // If -rescan was not requested, but the wallet height is less than the block database height, then we
    // must rescan from the wallet height to the block database height anyway to catch the wallet up. If rescan
    // was requested, then this starts from genesis. If the pindexRescan->nHeight (i.e. wallet best height was
    // less than or equal to the BlockV12Height, then the MRC request rescan above did not occur.
    if (pindexBest && pindexRescan && pindexBest != pindexRescan && pindexBest->nHeight > pindexRescan->nHeight)
    {
        uiInterface.InitMessage(_("Rescanning..."));
        LogPrintf("Rescanning last %i blocks (from block %i)...", pindexBest->nHeight - pindexRescan->nHeight, pindexRescan->nHeight);

        g_timer.GetTimes("rescan start", "init");

        {
            // As the MRC request scan above: extended while the scan's height advances.
            std::atomic<int> scanned_height{-1};
            sdnotify::ScopedStartupHeartbeat heartbeat(
                "Rescanning", [&scanned_height] { return scanned_height.load(std::memory_order_relaxed); });
            pwalletMain->ScanForWalletTransactions(pindexRescan, true, &scanned_height);
        }

        g_timer.GetTimes("rescan complete", "init");

        // As after the block index load: a stop requested during the rescan ends the
        // start now. The wallet keeps what the scan found; its best block is not moved,
        // so the next start scans from the same block, as it does after any start that
        // did not finish.
        if (ShutdownRequested()) {
            LogPrintf("Shutdown requested. Exiting.");
            return false;
        }

        // The wallet has seen the chain to its tip. A block connected later writes this too,
        // but not during the initial block download, and a wallet without the record would
        // scan from the first block again at the next start.
        // Not when a key made again during this start needs the chain scanned at the next one.
        if (!pwalletMain->m_rescan_at_next_start) {
            CWalletDB(walletFileName.string()).WriteBestBlock(CBlockLocator(pindexBest));
        }
    }

    // ********************************************************* Step 9: initialize GRC code

    // Initialize GRC code. It used to be in start node (step 12), but that is really too late. If loading block data
    // files from a reindex, bootstrap, or specified external file, the GRC code should already be initialized so that
    // ProcessBlock works properly. If the GRC code fails to initialize, return false (bail).
    if (!GRC::Initialize(threads, pindexBest)) return false;

    // ********************************************************* Step 10: import blocks

    // Step 2 refuses a bootstrap.dat together with -reindex or -loadblock.
    fs::path pathBootstrap = GetDataDir() / "bootstrap.dat";
    if (fs::exists(pathBootstrap)) {
        uiInterface.InitMessage(_("Importing bootstrap blockchain data file."));

        FILE *file = fsbridge::fopen(pathBootstrap, "rb");
        if (file) {
            fs::path pathBootstrapOld = GetDataDir() / "bootstrap.dat.old";
            LoadExternalBlockFile(file);
            if (!RenameOver(pathBootstrap, pathBootstrapOld))
            {
                uiInterface.InitMessage(_("Failed to rename bootstrap file to .old for backup purposes."));
            }
        }

        g_timer.GetTimes("load bootstrap file complete", "init");
    } else {
        // Finish off the reindexing, if specified. Step 2 refuses -reindex together with -loadblock.
        if (gArgs.GetBoolArg("-reindex")) {
            uiInterface.InitMessage(_("Reindexing blockchain from on disk block data files..."));

            // The true flag directs LoadBlockchainData to delete the input files after the load is complete.
            sdnotify::ScopedStartupHeartbeat heartbeat("Importing blocks");
            if (!GRC::Upgrade::LoadBlockchainData(block_data_files_to_load, true, true)) return false;

            g_timer.GetTimes("reindex complete", "init");
        }

        if (gArgs.GetArgs("-loadblock").size()) {
            uiInterface.InitMessage(_("Importing blockchain data file(s)."));

            // Step 7 checked the files given by -loadblock and put them in block_data_files_to_load.
            sdnotify::ScopedStartupHeartbeat heartbeat("Importing blocks");
            if (!GRC::Upgrade::LoadBlockchainData(block_data_files_to_load, false, false)) return false;

            g_timer.GetTimes("load blockchain file(s) complete", "init");
        }
    }

    // ********************************************************* Step 11: load peers

    // Ban manager instance should not already be instantiated
    assert(!g_banman);
    // Create ban manager instance.
    g_banman = std::make_unique<BanMan>(GetDataDir() / "banlist.dat", &uiInterface,
                                        gArgs.GetArg("-bantime", DEFAULT_MISBEHAVING_BANTIME));

    // Let a lifted/cleared/swept ban also reset the peer's misbehavior score,
    // which lives in PeerManagerImpl (issue #2558 PR 8b). Route through
    // g_peerman, constructed just below; the callback is only invoked once bans
    // are cleared at runtime, by which point g_peerman exists (null-guarded).
    g_banman->SetMisbehaviorClearCallback([](const CSubNet& sub_net) -> unsigned int {
        return g_peerman ? g_peerman->ClearMisbehaviorForSubnet(sub_net) : 0u;
    });

    // Connection manager (issue #2558 PR 3). Constructed here; its net threads
    // launch from StartNode -> g_connman->Start() in Step 12 below.
    assert(!g_connman);
    g_connman = std::make_unique<CConnman>(0, 0);

    // Message-processing manager (issue #2558 PR 8a/8b). Constructed before the
    // connection manager is Init'd so it can be wired in as the msgproc the net
    // threads drive (PR 8c).
    assert(!g_peerman);
    g_peerman = PeerManager::make(*g_connman, g_banman.get());
    // NOTE: g_peerman->StartScheduledTasks() is intentionally NOT called here --
    // g_scheduler is not constructed until later in AppInit2, so the previous
    // `if (g_scheduler) ...` call at this point was always a no-op. It is invoked
    // below, immediately after the scheduler is created.

    CConnman::Options conn_options;
    conn_options.nMaxOutbound      = (int) gArgs.GetArg("-maxoutboundconnections", 8);
    const int64_t requested_max    = gArgs.GetArg("-maxconnections", 125);
    conn_options.nMaxConnections   = requested_max < 950 ? (int) requested_max : 950;
    conn_options.m_msgproc         = g_peerman.get(); // issue #2558 PR 8c
    g_connman->Init(conn_options);

    // UPnP preference (issue #2558 PR 9d3): formerly the global fUseUPnP, set
    // here now that g_connman exists; read by CConnman::Start -> MapPort.
#ifdef USE_UPNP
    // Same rule the immediate-effect handler applies: no mapping when we are not
    // listening. The SoftSetBoolArg above only covers an unset -upnp, so an
    // explicit upnp=1 alongside -connect or -proxy would otherwise start the
    // port-map thread here and disagree with every later evaluation.
    g_connman->SetUseUPnP(gArgs.GetBoolArg("-listen", true) && gArgs.GetBoolArg("-upnp", USE_UPNP));
#endif

    uiInterface.InitMessage(_("Loading addresses..."));
    LogPrint(BCLog::LogFlags::NOISY, "Loading addresses...");

    {
        CAddrDB adb;
        if (!adb.Read(g_connman->GetAddrMan()))
            LogPrintf("Invalid or missing peers.dat; recreating");
    }

    LogPrintf("Loaded %i addresses from peers.dat.", g_connman->GetAddrMan().size());
    g_timer.GetTimes("Load peers complete", "init");

    // ********************************************************* Step 12: start node
    if (!CheckDiskSpace())
        return false;

    //// debug print
    if (LogInstance().WillLogCategory(BCLog::LogFlags::VERBOSE))
    {
        // cs_main is still held from the wallet-rescan block above; here we
        // only need cs_wallet for the wallet-side prints. Single-threaded
        // init context regardless.
        LOCK(pwalletMain->cs_wallet);

        LogPrintf("mapBlockIndex.size() = %" PRIszu,   mapBlockIndex.size());
        LogPrintf("nBestHeight = %d",            nBestHeight);

        LogPrintf("setKeyPool.size() = %" PRIszu,      pwalletMain->setKeyPool.size());
        LogPrintf("mapWallet.size() = %" PRIszu,       pwalletMain->mapWallet.size());
        LogPrintf("mapAddressBook.size() = %" PRIszu,  pwalletMain->mapAddressBook.size());
    }

    if (!threads->createThread(StartNode, nullptr, "Start Thread"))
        InitError(_("Error: could not start node"));

    // The stake miner is a staking thread, not a network thread, so it is
    // launched here rather than from StartNode(). It self-gates each loop
    // iteration via IsMiningAllowed(), so starting it concurrently with the
    // net threads is safe.
    g_stake_miner_thread = std::thread(ThreadStakeMiner, pwalletMain);

    // Start the lightweight task scheduler thread BEFORE the RPC server.
    //
    // A timed walletpassphrase refuses when the relock cannot be armed, because
    // granting an unlock with nothing to end it is the failure that design
    // exists to remove. Starting the RPC server first therefore opened a window
    // in which an autounlock that fires as soon as the port answers would be
    // refused and the wallet would stay locked. Measured at ~3s on a 515k
    // transaction wallet -- small, but it is the exact moment such a script
    // acts. The scheduler needs nothing from the RPC server, so it goes first
    // and the window does not exist.
    //
    // The other end needs no fix: shutdown stops the scheduler while the RPC
    // threads still run, so a relock armed then can be dropped -- but the
    // unlock is ephemeral (the master key is never serialized and no startup
    // path unlocks), so the process is exiting and the key dies with it. See
    // the reasoning on closed issue #3388.
    assert(!g_scheduler); // LINT-OK-ASSERT: single-threaded init invariant; a second scheduler would orphan the first
    g_scheduler = std::make_unique<CScheduler>();
    CScheduler::Function serviceLoop = std::bind(&CScheduler::serviceQueue, g_scheduler.get());
    threadGroup.create_thread(std::bind(&TraceThread<CScheduler::Function>, "grc-scheduler", serviceLoop));

    // Publish it for threads other than this one. Safe before the service thread
    // has entered serviceQueue: a task enqueued first is run when it gets there.
    g_scheduler_handle.store(g_scheduler.get(), std::memory_order_release);

    // The RPC listener has been open since the datadir lock, answering warmup to everything but
    // stop. Callers that need the scheduler above (walletpassphrase) are served from here.
    SetRPCWarmupFinished();
    LogPrintf("init: RPC server warmup finished");

    // ********************************************************* Step 13: finished

    if (!strErrors.str().empty())
        return InitError(strErrors.str());

    // Add wallet transactions that aren't already in a block to mapTransactions
    pwalletMain->ReacceptWalletTransactions();

    // Release spends the wallet remembers but the chain has not replayed, BEFORE
    // FixSpentCoins. After a chain reset or rollback the wallet still believes in
    // every spend it ever saw, so those coins read as gone and the balance
    // under-reports for the entire resync. FixSpentCoins cannot fix that on its own
    // -- it skips any transaction missing from the tx index, which right after a
    // reset is all of them -- and this needs no index at all.
    int nReleased;
    int64_t nAmountReleased;
    pwalletMain->ReleaseSpendsNotInActiveChain(nReleased, nAmountReleased);

    int nMismatchSpent;
    int64_t nBalanceInQuestion;
    pwalletMain->FixSpentCoins(nMismatchSpent, nBalanceInQuestion);


    // Register the PeerManager's recurring tasks now that the scheduler exists
    // (issue #2558). This call previously sat next to the PeerManager construction
    // above -- before g_scheduler was created -- so its `if (g_scheduler)` guard was
    // always false and it never fired. PeerManagerImpl::StartScheduledTasks is an
    // empty shell today, but wiring it at the correct point ensures any future
    // recurring task is actually scheduled rather than silently dropped. g_peerman
    // is constructed unconditionally above, so call it directly (asserting the
    // wiring explicit -- it can no longer be silently skipped -- rather than re-introducing a guard.
    g_peerman->StartScheduledTasks(*g_scheduler);

    // Gather some entropy once per minute.
    g_scheduler->scheduleEvery([]{
        RandAddPeriodic();
    }, std::chrono::minutes{1});

    // Wire the validation-signal layer (CValidationInterface / CMainSignals)
    // to the background scheduler now that g_scheduler exists, resolving the
    // long-standing TODO here (issue #3030, workstream B). Subscribers register
    // via RegisterValidationInterface; block/tx signals are emitted
    // synchronously today, but CallFunctionInValidationInterfaceQueue runs on
    // this scheduler thread.
    GetMainSignals().RegisterBackgroundSignalScheduler(*g_scheduler);

    // Subscribe the wallet to validation/mempool events now that the signal
    // layer is wired (issue #3030, workstream B).
    RegisterValidationInterface(pwalletMain);

    // Bridge chain-tip updates to the legacy ui_interface block notification so
    // the Qt models keep receiving them (issue #3030, workstream B3).
    RegisterValidationInterface(&g_ui_notification_bridge);

    // Subscribe the PSGT pool (#2910) to mempool/block events: pooled PSGTs
    // whose inputs get spent are evicted on mempool admission (fast) and on
    // block connection (authoritative).
    RegisterValidationInterface(&g_psgt_pool);

    // Subscribe the peer manager so the new-tip inventory relay (moved out of
    // AcceptBlock) hangs off UpdatedBlockTip like Bitcoin's net_processing --
    // the PeerManager-as-subscriber half of workstream B3 (#3030), issue
    // #3125 C8. g_peerman was constructed in Step 12 above; note StartNode is
    // already running, so a block accepted from a live peer before this point
    // no longer relays (the pre-move AcceptBlock loop did) -- a sub-second
    // window, registration cannot precede the scheduler wiring above.
    RegisterValidationInterface(g_peerman.get());

    // The GUI state cache (node/gui_cache.h): the node computes the state the GUI
    // shows that needs cs_main and pushes it, so the GUI never takes cs_main to
    // refresh it. Chain state and the wallet are loaded by here. It makes updates
    // only while a GUI is subscribed (interfaces::GuiState::handleChanged), so a
    // node with no GUI attached pays nothing for them. SetBestChain keeps it
    // fresh in its own scope; the timer delivers each new snapshot and each MRC
    // quote a GUI asks for, and takes cs_main only for what SetBestChain leaves
    // pending and for those requests.
    node::StartGuiCache(std::make_unique<node::GuiCache>(
        node::MakeProductionCompute(),
        [](const interfaces::GuiStateSnapshot& snapshot) { uiInterface.GuiStateChanged(snapshot); },
        node::GUI_CACHE_MIN_INTERVAL, node::GUI_CACHE_TICK,
        [](uint64_t request_id, const interfaces::MRCSnapshot& quote) {
            uiInterface.GuiStateMRCQuote(request_id, quote);
        }));

    // The cache's other triggers. Their signals are emitted under other locks
    // (MinerStatusChanged under the miner-status lock, the wallet's transaction
    // signal under cs_wallet), so each handler only marks the parts its signal
    // changes and wakes the timer; it never updates in its own scope. A miner
    // pass, about every eight seconds while staking, changes no input of the
    // staking-time estimate, so it marks MINER alone; the cache recomputes the
    // estimate when the pushed staking flag flips.
    {
        const auto mark = [](uint32_t parts) {
            return interfaces::GuardNotify([parts](auto&&...) {
                if (node::GuiCache* cache = node::GetGuiCache()) cache->MarkDirty(parts);
            });
        };

        const uint32_t researcher = node::GuiCache::RESEARCHER | node::GuiCache::MRC;
        const uint32_t wallet = node::GuiCache::BALANCES | node::GuiCache::MRC | node::GuiCache::ETTS;

        g_gui_cache_handlers.push_back(interfaces::MakeSignalHandler(
            uiInterface.MRCChanged_connect(mark(node::GuiCache::MRC))));
        g_gui_cache_handlers.push_back(interfaces::MakeSignalHandler(
            uiInterface.ResearcherChanged_connect(mark(researcher))));
        g_gui_cache_handlers.push_back(interfaces::MakeSignalHandler(
            uiInterface.BeaconChanged_connect(mark(researcher))));
        g_gui_cache_handlers.push_back(interfaces::MakeSignalHandler(
            uiInterface.AccrualChangedFromStakeOrMRC_connect(mark(researcher))));
        g_gui_cache_handlers.push_back(interfaces::MakeSignalHandler(
            uiInterface.MinerStatusChanged_connect(mark(node::GuiCache::MINER))));

        if (pwalletMain) {
            g_gui_cache_handlers.push_back(interfaces::MakeSignalHandler(
                pwalletMain->NotifyStatusChanged.connect(mark(wallet))));
            g_gui_cache_handlers.push_back(interfaces::MakeSignalHandler(
                pwalletMain->NotifyTransactionChanged.connect(mark(wallet))));
            g_gui_cache_handlers.push_back(interfaces::MakeSignalHandler(
                pwalletMain->NotifyTransactionsBulkChanged.connect(mark(wallet))));
        }
    }

    // Three-layer PSGT pool notification (#2910), the -pollnotify pattern:
    // the pool fires this hook outside its lock for every mutation; it fans
    // out to the uiInterface signal (Qt models/toasts) and the -psgtnotify
    // external command (headless workflows: email, SMS, webhook).
    g_psgt_pool.m_notify_hook = [](const PSGTPoolEntry& entry, PSGTPoolChangeType change,
                                   std::optional<PSGTRemovalReason> reason) {
        const ChangeType status =
            change == PSGTPoolChangeType::ADDED ? CT_NEW :
            change == PSGTPoolChangeType::UPDATED ? CT_UPDATED : CT_DELETED;

        // Carry the removal reason (as int) on a removal; -1 for add/update.
        const int reason_code =
            (change == PSGTPoolChangeType::ADDED || change == PSGTPoolChangeType::UPDATED)
                ? -1
                : static_cast<int>(reason.value_or(PSGTRemovalReason::LOCAL_REMOVE));
        uiInterface.PSGTPoolChanged(entry.revision_hash, status, reason_code);

#if HAVE_SYSTEM
        std::string strCmd = gArgs.GetArg("-psgtnotify", std::string{});

        if (!strCmd.empty()) {
            const std::string event =
                change == PSGTPoolChangeType::ADDED ? "added" :
                change == PSGTPoolChangeType::UPDATED ? "updated" :
                PSGTRemovalReasonToString(reason.value_or(PSGTRemovalReason::LOCAL_REMOVE));

            ReplaceAll(strCmd, "%s1", entry.image.ToString());
            ReplaceAll(strCmd, "%s2", event);
            ReplaceAll(strCmd, "%s3", entry.tx_hash.ToString());
            boost::thread t(runCommand, strCmd);
            t.detach(); // run free; never let t's destructor join/terminate
        }
#endif
    };

    g_scheduler->scheduleEvery([]{
        g_banman->DumpBanlist();
    }, std::chrono::seconds{DUMP_BANS_INTERVAL});

    // Erase misbehavior entries that have decayed to zero, on the ban list's schedule.
    g_scheduler->scheduleEvery([]{
        if (g_peerman) g_peerman->SweepDecayedMisbehavior();
    }, std::chrono::seconds{DUMP_BANS_INTERVAL});

    // Periodically expire stale PSGT pool entries (EXPIRY_SECONDS). The pool's
    // capacity self-healing -- slots reopen as PSGTs complete or expire -- relies
    // on this running; without it, entries whose funding is never spent leak their
    // slot permanently and a full pool would reject all new images indefinitely.
    g_scheduler->scheduleEvery([]{
        g_psgt_pool.EraseExpired(GetAdjustedTime());
    }, std::chrono::minutes{5});

    // Periodically rebroadcast the node's own transactions still awaiting initial
    // broadcast (the unbroadcast set). Runs on the scheduler thread, which holds no
    // per-node locks, so relaying here cannot invert the socket handler's
    // m_nodes_mutex -> cs_vSend order.
    g_scheduler->scheduleEvery([]{
        ResendUnbroadcastTransactions();
    }, std::chrono::minutes{12});

    // Sweep expired orphan transactions. The pool's count limit only applies when
    // something new is inserted, so without this a peer can fill it and go quiet,
    // leaving it full until unrelated traffic happens to evict entries at random.
    // Five minutes against a twenty-minute TTL, matching the PSGT pool sweep above.
    g_scheduler->scheduleEvery([]{
        ExpireOrphanTransactions(GetAdjustedTime());
    }, std::chrono::minutes{5});

    // Periodically rebroadcast the wallet's own unconfirmed transactions. This
    // was previously driven per-pass from net_processing::SendMessages via the
    // setpwalletRegistered ResendWalletTransactions wrapper; it now self-
    // schedules here, retiring that wrapper (issue #3030).
    // CWallet::ResendWalletTransactions self-rate-limits (random ~10x block
    // spacing, gated on IBD / OutOfSyncByAge / new-block-seen), so a 60s poll
    // reproduces the old cadence. TRY_LOCK(cs_main) matches the other
    // wallet-touching scheduled jobs (RunBackupJob, RunRenewBeaconJob): when
    // cs_main is busy (reorg/IBD) the cycle is skipped rather than stalling the
    // shared scheduler thread, and the next poll is 60s away. Shutdown-safe: the
    // scheduler thread is joined (threadGroup.join_all(), see Shutdown()) before
    // g_connman and pwalletMain
    // are torn down, so this can never deref freed state.
    g_scheduler->scheduleEvery(CatchAndLogJob("ResendWalletTransactions", []{
        if (!pwalletMain) return;
        TRY_LOCK(cs_main, locked_main);
        if (!locked_main) return;
        pwalletMain->ResendWalletTransactions();
    }), std::chrono::seconds{60});

    GRC::ScheduleBackgroundJobs(*g_scheduler);

    // Reload the node's own unbroadcast transactions as unbroadcast.dat last
    // recorded them. Each is re-accepted through AcceptToMemoryPool (dropping
    // anything already confirmed or now invalid) and marked unbroadcast again, so
    // the scheduled ResendUnbroadcastTransactions() announces it. Runs after the
    // chainstate is loaded and the node has started, so re-validation sees the
    // current tip.
    if (gArgs.GetBoolArg("-persistmempool", true)) {
        const fs::path unbroadcast_path = GetDataDir() / "unbroadcast.dat";

        bool persist = node::LoadUnbroadcast(mempool, unbroadcast_path);

        if (!persist) {
            // The file exists but could not be read: a format from another
            // release, corruption, or an I/O error. Keep it for inspection, rather
            // than let the first write below replace it. The rename replaces an
            // earlier unreadable file, so the latest one is kept. If it cannot even
            // be moved, leave the set unpersisted for this run.
            fs::path unreadable_path = unbroadcast_path;
            unreadable_path += ".bad";

            boost::system::error_code ec;
            fs::rename(unbroadcast_path, unreadable_path, ec);
            persist = !ec;

            LogPrintf("WARNING: %s: could not reload %s; %s", __func__, unbroadcast_path.string(),
                      persist ? strprintf("moved it to %s", unreadable_path.string())
                              : strprintf("could not move it aside (%s), so the unbroadcast set "
                                          "is not persisted this run", ec.message()));
        }

        if (persist) {
            // The pool now holds what the reload kept, which is nothing if the file
            // was moved aside, so writes may start: the first pass rewrites the file
            // with it. From here on the file follows the set pass by pass (see
            // UNBROADCAST_PERSIST_INTERVAL), rather than only at a clean shutdown.
            g_unbroadcast_persister.Enable(unbroadcast_path);

            g_scheduler->scheduleEvery([]{
                g_unbroadcast_persister.WriteIfChanged(mempool);
            }, node::UNBROADCAST_PERSIST_INTERVAL);
        }
    }

    #if HAVE_SYSTEM
        StartupNotify(gArgs);
    #endif

    uiInterface.InitMessage(_("Done loading"));
    g_timer.GetTimes("Done loading", "init");

    g_timer.DeleteTimer("init");

    return true;
}
