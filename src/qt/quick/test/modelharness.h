// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_MODELHARNESS_H
#define BITCOIN_QT_QUICK_TEST_MODELHARNESS_H

#include "qmltestutil.h"

#include <interfaces/node.h>
#include <interfaces/wallet_coin_source.h>
#include <interfaces/wallet_tx_source.h>
#include <qt/clientmodel.h>
#include <qt/guifrontend.h>
#include <qt/guistatecache.h>
#include <qt/mrcmodel.h>
#include <qt/optionsmodel.h>
#include <qt/researcher/researchermodel.h>
#include <qt/test/interfacefakes.h>
#include <qt/test/modelfakes.h>
#include <qt/voting/votingmodel.h>
#include <qt/walletmodel.h>
#include <util.h>

#include <QCoreApplication>
#include <QSettings>
#include <QString>
#include <QTemporaryDir>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace qml_test {

//! Whether the node lets a settings change through that needs the wallet
//! passphrase: the wallet is unencrypted or fully unlocked, or its capability
//! is one for settings.
inline bool SettingsElevated(const qt_test::ScriptedWallet& wallet)
{
    const interfaces::WalletLockState state = wallet.lockState();
    return !state.crypted || (!state.locked && !state.unlocked_for_staking_only) ||
           wallet.capability() == CapabilityKind::Settings;
}

//! The sidestake fake with its edit commands counted and its settings
//! notification kept, so a test can tell whether a command reached it. With
//! m_elevation_wallet set, each command reads m_elevated from that wallet. As
//! in the node, an add that is stored answers with its address, and one for an
//! address in the canned local rows is a duplicate, passphrase or not.
class RecordingSideStakeManager : public qt_test::FakeSideStakeManager
{
public:
    int m_set_allocation_calls{0};
    int m_set_description_calls{0};
    qt_test::ScriptedWallet* m_elevation_wallet{nullptr};
    //! What the last setAllocation call was given.
    std::string m_last_allocation_address;
    double m_last_allocation{0.0};
    //! What the last setDescription call was given.
    std::string m_last_description_address;
    std::string m_last_description;
    //! Called at the end of each setAllocation when set: another writer's
    //! change, seen by the read that follows a stored allocation.
    std::function<void()> m_after_set_allocation;
    //! Called at the start of each entries() when set; a test throws from it.
    std::function<void()> m_before_entries;
    //! The last callback handleRwSettingsUpdated was given.
    interfaces::RwSettingsUpdatedFn m_rw_settings_fn;

    interfaces::SideStakeSnapshot entries() override
    {
        if (m_before_entries) m_before_entries();
        return FakeSideStakeManager::entries();
    }
    interfaces::SideStakeEditResult addLocal(const std::string& address, double allocation_percent,
                                             const std::string& description) override
    {
        readElevation();
        interfaces::SideStakeEditResult result =
            FakeSideStakeManager::addLocal(address, allocation_percent, description);
        const bool stored = result.status == interfaces::SideStakeEditStatus::OK;
        if (!stored && result.status != interfaces::SideStakeEditStatus::ELEVATION_REQUIRED) return result;
        for (const interfaces::SideStakeEntry& entry : m_snapshot.entries) {
            if (entry.is_mandatory || entry.address != address) continue;
            result.status = interfaces::SideStakeEditStatus::DUPLICATE_ADDRESS;
            return result;
        }
        if (stored) result.address = address;
        return result;
    }
    interfaces::SideStakeEditResult deleteLocal(const std::string& address) override
    {
        readElevation();
        return FakeSideStakeManager::deleteLocal(address);
    }
    interfaces::SideStakeEditResult setAllocation(const std::string& address, double allocation_percent) override
    {
        readElevation();
        ++m_set_allocation_calls;
        m_last_allocation_address = address;
        m_last_allocation = allocation_percent;
        const interfaces::SideStakeEditResult result = FakeSideStakeManager::setAllocation(address, allocation_percent);
        if (m_after_set_allocation) m_after_set_allocation();
        return result;
    }
    interfaces::SideStakeEditResult setDescription(const std::string& address,
                                                   const std::string& description) override
    {
        readElevation();
        ++m_set_description_calls;
        m_last_description_address = address;
        m_last_description = description;
        return FakeSideStakeManager::setDescription(address, description);
    }
    std::unique_ptr<interfaces::Handler> handleRwSettingsUpdated(interfaces::RwSettingsUpdatedFn fn) override
    {
        m_rw_settings_fn = std::move(fn);
        return interfaces::MakeCleanupHandler([] {});
    }

private:
    void readElevation()
    {
        if (m_elevation_wallet) m_elevated = SettingsElevated(*m_elevation_wallet);
    }
};

//! Fake interfaces::Node for the status adapters: settable values for every
//! node read they make. getWarnings, getScraperConvergenceSnapshot and
//! checkForLatestUpdate can each be held at their start on a Latch, and record
//! their calling thread and count their calls; getCorePaths can be held too,
//! and records its thread. getSettingBool counts its "disableupdatecheck"
//! reads. getTotalBytesRecv counts the GUI thread's calls, which are the client
//! model's poll, and can throw there as a call does whose connection was lost;
//! it counts every other thread's, which are the traffic sampler's, apart from
//! them. The peers, the bans, the diagnostics and the core's paths are
//! scripted, and the peer and ban commands recorded with their thread. The
//! settings reads and writes take the lock, because the settings adapter reads
//! them on the serial lane; a test reads the recorded batches through
//! changeCalls(). handleRwSettingsUpdated keeps its callback, which
//! fireRwSettingsUpdated() calls. With m_elevation_wallet set, changeSettings
//! reads m_elevated from that wallet.
//! m_before_change, when set, is called at the start of changeSettings; a test
//! throws from it, as a call to a node that fails does. m_before_setting_bool
//! is the same for getSettingBool, on whichever thread calls it.
class StatusFakeNode : public qt_test::FakeNode
{
public:
    std::atomic<int> m_node_count{0};
    std::atomic<bool> m_testnet{false};
    std::atomic<bool> m_mainnet{false};
    qt_test::ScriptedWallet* m_elevation_wallet{nullptr};
    std::function<void()> m_before_change;
    std::function<void()> m_before_setting_bool;

    // Optional latches, waited on at the start of the call when set.
    Latch* m_warnings_latch{nullptr};
    Latch* m_scraper_latch{nullptr};
    Latch* m_update_check_latch{nullptr};
    Latch* m_core_paths_latch{nullptr};

    // Recorded calls.
    std::atomic<int> m_warnings_calls{0};
    std::atomic<std::thread::id> m_warnings_thread{};
    std::atomic<int> m_scraper_calls{0};
    std::atomic<std::thread::id> m_scraper_thread{};
    std::atomic<int> m_update_check_calls{0};
    std::atomic<int> m_disable_update_check_reads{0};
    std::atomic<int> m_traffic_reads{0};

    //! When true, getTotalBytesRecv throws on the GUI thread.
    std::atomic<bool> m_traffic_throws{false};
    //! getTotalBytesRecv calls on any other thread.
    std::atomic<int> m_sampler_reads{0};
    std::atomic<uint64_t> m_total_recv{0};
    std::atomic<uint64_t> m_total_sent{0};

    //! One banNode, unban or disconnectNode call.
    struct PeerCall {
        std::string name;
        int64_t node_id{0};
        int64_t seconds{0};
        std::string subnet;
        std::thread::id thread{};
    };
    std::atomic<int> m_get_peers_calls{0};
    std::atomic<int> m_get_banned_calls{0};
    std::atomic<bool> m_unban_result{false};
    std::atomic<bool> m_disconnect_result{false};
    Latch* m_diagnostics_latch{nullptr};
    std::atomic<int> m_diagnostics_calls{0};
    std::atomic<std::thread::id> m_diagnostics_thread{};
    std::atomic<std::thread::id> m_core_paths_thread{};

    void setWarnings(std::string warnings)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_warnings = std::move(warnings);
    }
    void setClientVersion(std::string version)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_client_version = std::move(version);
    }
    void setScraperSnapshot(interfaces::ScraperConvergenceSnapshot snapshot)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_scraper_snapshot = std::move(snapshot);
    }
    void setLatestVersion(interfaces::LatestVersionInfo info)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_latest_version = std::move(info);
    }
    //! What getCorePaths returns; until it is set, FakeNode's paths.
    void setCorePaths(interfaces::CorePaths paths)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_core_paths = std::move(paths);
    }
    //! getCorePaths throws std::runtime_error with this text.
    void setCorePathsThrow(std::string what)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_core_paths_throw = std::move(what);
    }
    //! The thread of the last checkForLatestUpdate call.
    std::thread::id updateCheckThread() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_update_check_thread;
    }

    void setPeers(std::vector<interfaces::PeerInfo> peers)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_peers = std::move(peers);
    }
    void setBanned(std::vector<interfaces::BannedNode> banned)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_banned = std::move(banned);
    }
    void setDiagnostics(std::vector<interfaces::DiagnosticResult> results)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_diagnostics = std::move(results);
    }
    //! A copy of the recorded peer and ban commands.
    std::vector<PeerCall> peerCalls() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_peer_calls;
    }

    int getNodeCount() override { return m_node_count; }
    uint64_t getTotalBytesRecv() override
    {
        if (std::this_thread::get_id() != m_gui_thread) {
            ++m_sampler_reads;
            return m_total_recv;
        }
        ++m_traffic_reads;
        if (m_traffic_throws) throw std::runtime_error("IPC client method called after disconnect.");
        return m_total_recv;
    }
    uint64_t getTotalBytesSent() override { return m_total_sent; }
    std::vector<interfaces::PeerInfo> getPeers() override
    {
        ++m_get_peers_calls;
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_peers;
    }
    std::vector<interfaces::BannedNode> getBanned() override
    {
        ++m_get_banned_calls;
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_banned;
    }
    void banNode(int64_t node_id, int64_t ban_time_seconds) override
    {
        record({"banNode", node_id, ban_time_seconds, {}, std::this_thread::get_id()});
    }
    bool unban(const std::string& subnet) override
    {
        record({"unban", 0, 0, subnet, std::this_thread::get_id()});
        return m_unban_result;
    }
    bool disconnectNode(int64_t node_id) override
    {
        record({"disconnectNode", node_id, 0, {}, std::this_thread::get_id()});
        return m_disconnect_result;
    }
    std::vector<interfaces::DiagnosticResult> runDiagnostics() override
    {
        m_diagnostics_thread = std::this_thread::get_id();
        ++m_diagnostics_calls;
        if (m_diagnostics_latch) m_diagnostics_latch->wait();
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_diagnostics;
    }
    bool isTestNet() override { return m_testnet; }
    bool isMainNet() override { return m_mainnet; }
    std::string getClientVersion() override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_client_version;
    }
    bool getSettingBool(const std::string& name, bool default_val) override
    {
        if (m_before_setting_bool) m_before_setting_bool();
        if (name == "disableupdatecheck") ++m_disable_update_check_reads;
        std::lock_guard<std::mutex> lock(m_mutex);
        return FakeNode::getSettingBool(name, default_val);
    }
    int64_t getSettingInt(const std::string& name, int64_t default_val) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return FakeNode::getSettingInt(name, default_val);
    }
    std::string getSettingStr(const std::string& name, const std::string& default_val) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return FakeNode::getSettingStr(name, default_val);
    }
    interfaces::SettingChangeResult changeSettings(
        const std::vector<std::pair<std::string, std::string>>& settings) override
    {
        if (m_before_change) m_before_change();
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_elevation_wallet) m_elevated = SettingsElevated(*m_elevation_wallet);
        return FakeNode::changeSettings(settings);
    }
    //! Sets one stored setting, as another writer would.
    void setSetting(const std::string& name, const std::string& value)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_settings[name] = value;
    }
    //! A copy of the recorded changeSettings batches.
    std::vector<std::vector<std::pair<std::string, std::string>>> changeCalls() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_change_calls;
    }
    std::unique_ptr<interfaces::Handler> handleRwSettingsUpdated(RwSettingsUpdatedFn fn) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_rw_settings_fn = std::move(fn);
        return interfaces::MakeCleanupHandler([] {});
    }
    //! Calls the stored settings callback, as the node does after a write;
    //! does nothing when none is stored.
    void fireRwSettingsUpdated()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_rw_settings_fn) m_rw_settings_fn();
    }
    interfaces::CorePaths getCorePaths() override
    {
        m_core_paths_thread = std::this_thread::get_id();
        if (m_core_paths_latch) m_core_paths_latch->wait();
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_core_paths_throw) throw std::runtime_error(*m_core_paths_throw);
        return m_core_paths ? *m_core_paths : FakeNode::getCorePaths();
    }
    std::string getWarnings() override
    {
        if (m_warnings_latch) m_warnings_latch->wait();
        m_warnings_thread = std::this_thread::get_id();
        ++m_warnings_calls;
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_warnings;
    }
    interfaces::ScraperConvergenceSnapshot getScraperConvergenceSnapshot() override
    {
        if (m_scraper_latch) m_scraper_latch->wait();
        m_scraper_thread = std::this_thread::get_id();
        ++m_scraper_calls;
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_scraper_snapshot;
    }
    interfaces::LatestVersionInfo checkForLatestUpdate() override
    {
        if (m_update_check_latch) m_update_check_latch->wait();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_update_check_thread = std::this_thread::get_id();
        ++m_update_check_calls;
        return m_latest_version;
    }

private:
    void record(PeerCall call)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_peer_calls.push_back(std::move(call));
    }

    //! The thread that builds the fake, which in a test is the GUI thread.
    const std::thread::id m_gui_thread{std::this_thread::get_id()};
    mutable std::mutex m_mutex;
    std::vector<interfaces::PeerInfo> m_peers;
    std::vector<interfaces::BannedNode> m_banned;
    std::vector<interfaces::DiagnosticResult> m_diagnostics;
    std::vector<PeerCall> m_peer_calls;
    std::string m_warnings;
    std::string m_client_version;
    interfaces::ScraperConvergenceSnapshot m_scraper_snapshot;
    interfaces::LatestVersionInfo m_latest_version;
    std::thread::id m_update_check_thread{};
    RwSettingsUpdatedFn m_rw_settings_fn;
    std::optional<interfaces::CorePaths> m_core_paths;
    std::optional<std::string> m_core_paths_throw;
};

//! How many ModelHarnessIsolation objects are alive (at most one).
inline int g_live_harnesses = 0;

//! Points the settings and the datadir at temporary directories for the life
//! of a harness, so OptionsModel and GetDataDir never reach the user's own. It
//! is the harness's first member: it runs before OptionsModel::Init opens
//! QSettings, and is undone after every model is gone. At most one is alive:
//! QSettings::setPath has no getter, so an inner harness could not put back an
//! outer harness's path.
class ModelHarnessIsolation
{
public:
    ModelHarnessIsolation()
    {
        // Every check runs before any setting changes.
        if (g_live_harnesses > 0) {
            throw std::logic_error("ModelHarnessIsolation: another model harness is already alive");
        }
        if (QCoreApplication::organizationName() == QLatin1String("Gridcoin") ||
            QCoreApplication::applicationName().startsWith(QLatin1String("Gridcoin-Qt"))) {
            throw std::logic_error("ModelHarnessIsolation: the application names are Gridcoin's own; "
                                   "a harness would replace the user's settings path");
        }
        if (!m_settings_root.isValid() || !m_data_dir.isValid()) {
            // An empty -datadir would resolve to the default datadir.
            throw std::runtime_error("ModelHarnessIsolation: a temporary directory could not be created");
        }

        m_previous_organization = QCoreApplication::organizationName();
        m_previous_application = QCoreApplication::applicationName();
        m_previous_format = QSettings::defaultFormat();
        m_previous_datadir_set = gArgs.IsArgSet("-datadir");
        m_previous_datadir = gArgs.GetArg("-datadir", "");

        QCoreApplication::setOrganizationName(QStringLiteral("GridcoinTest"));
        QCoreApplication::setApplicationName(QStringLiteral("modelharness"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_settings_root.path());
        gArgs.ForceSetArg("-datadir", m_data_dir.path().toStdString());
        gArgs.ClearPathCache();
        ++g_live_harnesses;
    }

    ~ModelHarnessIsolation()
    {
        QSettings().clear();
        if (m_previous_datadir_set) {
            gArgs.ForceSetArg("-datadir", m_previous_datadir);
        } else {
            gArgs.ClearForcedArg("-datadir");
        }
        gArgs.ClearPathCache();
        QCoreApplication::setOrganizationName(m_previous_organization);
        QCoreApplication::setApplicationName(m_previous_application);
        QSettings::setDefaultFormat(m_previous_format);
        --g_live_harnesses;
    }

    ModelHarnessIsolation(const ModelHarnessIsolation&) = delete;
    ModelHarnessIsolation& operator=(const ModelHarnessIsolation&) = delete;

    //! The directory the settings file is written under.
    QString settingsRoot() const { return m_settings_root.path(); }
    //! The directory -datadir points at.
    QString dataDirRoot() const { return m_data_dir.path(); }

private:
    QTemporaryDir m_settings_root;
    QTemporaryDir m_data_dir;
    QString m_previous_organization;
    QString m_previous_application;
    QSettings::Format m_previous_format{QSettings::NativeFormat};
    bool m_previous_datadir_set{false};
    std::string m_previous_datadir;
};

//! The five GUI models GuiMain builds, over fakes, in GuiMain's order, with
//! the settings and datadir isolated. The state the core pushes comes from a
//! FakeGuiState, which a test pushes with push() and the helpers built on it.
//! Members are destroyed in reverse order: the models first, then the fakes,
//! then the isolation.
class ModelHarness
{
public:
    //! `wallet` stands behind the real WalletModel, so a test can pass a
    //! derived fake. `source`, when given, is the model's transaction source
    //! instead of `tx_source`; it must outlive the harness.
    explicit ModelHarness(std::unique_ptr<qt_test::QmlFakeWallet> wallet = std::make_unique<qt_test::QmlFakeWallet>(),
                          interfaces::WalletTxSource* source = nullptr)
        : wallet_fake(std::move(wallet)), model_tx_source(source ? *source : tx_source)
    {
        // As GuiMain does: the wallet model reads the client model's cache.
        wallet_model.setGuiState(client.guiState());
    }

    //! Push the core's next snapshot, the last one with
    //! `change` applied and its sequence one higher, then run the queued
    //! delivery (GuiStateCache queues each push to the GUI thread). The
    //! ClientModel signals a push emits then reach whatever is attached.
    template <typename Change>
    void push(Change change)
    {
        interfaces::GuiStateSnapshot next = gui_state.m_snapshot;
        ++next.sequence;
        change(next);
        gui_state.Push(next);
        QCoreApplication::sendPostedEvents(nullptr, 0);
    }

    //! Push the researcher context's snapshot as the core's researcher part.
    void pushResearcher()
    {
        push([this](interfaces::GuiStateSnapshot& next) {
            next.has_researcher = true;
            next.researcher = researcher_context.m_snapshot;
        });
    }

    //! Push a tip: its height and its block time.
    void pushTip(int height, int64_t tip_time)
    {
        push([&](interfaces::GuiStateSnapshot& next) {
            next.height = height;
            next.tip_time = tip_time;
        });
    }

    //! Push the miner's part: why it is not staking.
    void pushMinerErrors(const std::string& errors)
    {
        push([&](interfaces::GuiStateSnapshot& next) { next.miner_errors = errors; });
    }

    //! Push a synced node (not in initial download, not out of sync), which
    //! makes polls available (VotingModel::available).
    void pushSynced()
    {
        push([](interfaces::GuiStateSnapshot& next) {
            next.initial_download = false;
            next.out_of_sync = false;
        });
    }

    ModelHarness(const ModelHarness&) = delete;
    ModelHarness& operator=(const ModelHarness&) = delete;

    qt_test::QmlFakeWallet& wallet() { return *wallet_fake; }

    //! The models as QmlFrontEnd::attachModels takes them.
    ModelBundle bundle()
    {
        return ModelBundle{client,         wallet_model,       mrc,     researcher, voting,
                           voting_manager, researcher_context, psgt, wallet_fake};
    }

    ModelHarnessIsolation isolation;
    StatusFakeNode node;
    RecordingSideStakeManager side_stakes;
    OptionsModel options{node, side_stakes};
    std::shared_ptr<qt_test::QmlFakeWallet> wallet_fake;
    qt_test::QmlFakeWalletTxSource tx_source;
    interfaces::WalletTxSource& model_tx_source;
    std::shared_ptr<interfaces::WalletCoinSource> coin_source{interfaces::MakeSyntheticCoinSource(0, 1)};
    qt_test::FakeResearcherContext researcher_context;
    qt_test::QmlFakeVotingManager voting_manager;
    qt_test::QmlFakeMRC mrc_fake;
    qt_test::FakeGuiState gui_state;
    //! The PSGT context the bundle holds; none unless a test sets its own.
    interfaces::PSGTPoolContext* psgt{nullptr};
    ClientModel client{node, gui_state, &options};
    WalletModel wallet_model{*wallet_fake, model_tx_source, *coin_source, &options};
    ResearcherModel researcher{researcher_context, gui_state, *client.guiState()};
    MRCModel mrc{mrc_fake, gui_state, &wallet_model, &client, &researcher};
    VotingModel voting{voting_manager, researcher_context, client, options, wallet_model};
};

} // namespace qml_test

#endif // BITCOIN_QT_QUICK_TEST_MODELHARNESS_H
