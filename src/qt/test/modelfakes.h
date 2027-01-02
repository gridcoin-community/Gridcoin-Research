// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_MODELFAKES_H
#define BITCOIN_QT_TEST_MODELFAKES_H

#include "interfaces/handler.h"
#include "interfaces/mrc.h"
#include "interfaces/voting.h"
#include "interfaces/wallet.h"
#include "interfaces/wallet_tx_source.h"
#include "qt/test/interfacefakes.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

//! Fakes of the interfaces the GUI models read, so a test can build the real
//! ClientModel, WalletModel, ResearcherModel, MRCModel and VotingModel over
//! in-memory values. Beside interfacefakes.h and free of Qt and of the QML
//! module, so the Widgets tests can use them too. Each fake records the thread
//! of the calls a test asks about, and can hold a call at its start on a
//! FakeLatch until the test opens it.
namespace qt_test {

//! A gate a fake waits on until a test opens it; bounded (30 s), so a test
//! that forgets to open it fails instead of hanging.
class FakeLatch
{
public:
    std::atomic<bool> open{false};

    void wait()
    {
        for (int i = 0; i < 30000 && !open; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};

//! Fake interfaces::Wallet: settable balances and lock state; records the
//! thread of the last balance read and of the last lock-state read, and counts
//! address-label lookups. Every other method answers with an empty default.
class QmlFakeWallet : public interfaces::Wallet
{
public:
    // Settable values.
    std::atomic<int64_t> m_balance{0};
    std::atomic<int64_t> m_stake{0};
    std::atomic<int64_t> m_unconfirmed_balance{0};
    std::atomic<int64_t> m_immature_balance{0};
    std::atomic<int> m_num_transactions{0};
    interfaces::WalletLockState m_lock_state;
    //! While set, tryGetBalances bows out (returns false).
    bool m_balances_bow_out{false};

    // Optional latches, waited on at the start of the call when set.
    FakeLatch* m_lock_state_latch{nullptr};
    FakeLatch* m_balance_latch{nullptr};

    // Recorded calls.
    std::atomic<std::thread::id> m_balance_thread{};
    std::atomic<std::thread::id> m_lock_state_thread{};
    std::atomic<int> m_address_label_calls{0};

    int64_t getBalance() override
    {
        BalanceRead();
        return m_balance;
    }
    int64_t getStake() override
    {
        BalanceRead();
        return m_stake;
    }
    int64_t getUnconfirmedBalance() override
    {
        BalanceRead();
        return m_unconfirmed_balance;
    }
    int64_t getImmatureBalance() override
    {
        BalanceRead();
        return m_immature_balance;
    }
    bool tryGetBalances(interfaces::WalletBalances& balances) override
    {
        BalanceRead();
        if (m_balances_bow_out) return false;
        balances.balance = m_balance;
        balances.stake = m_stake;
        balances.unconfirmed_balance = m_unconfirmed_balance;
        balances.immature_balance = m_immature_balance;
        return true;
    }
    int getNumTransactions() override { return m_num_transactions; }
    interfaces::WalletLockState getLockState() override
    {
        if (m_lock_state_latch) m_lock_state_latch->wait();
        m_lock_state_thread = std::this_thread::get_id();
        return m_lock_state;
    }
    bool isUnlockedForStakingOnly() override { return false; }
    bool getUnlockStakingOnlyFlag() override { return false; }
    bool encryptWallet(const SecureString& /*passphrase*/) override { return false; }
    bool lockWallet() override { return false; }
    bool restrictToStakingOnly() override { return false; }
    bool elevateWallet(const SecureString& /*passphrase*/) override { return false; }
    bool unlockWallet(const SecureString& /*passphrase*/, bool /*staking_only*/) override { return false; }
    bool changeWalletPassphrase(const SecureString& /*old_passphrase*/,
                                const SecureString& /*new_passphrase*/) override
    {
        return false;
    }
    bool getPubKey(const CKeyID& /*address*/, CPubKey& /*pub_key_out*/) override { return false; }
    bool getKeyFromPool(const std::string& /*label*/, CPubKey& /*pub_key_out*/) override { return false; }
    std::vector<interfaces::WalletOutput> getOutputs(const std::vector<COutPoint>& /*outpoints*/) override
    {
        return {};
    }
    interfaces::CoinControlSummary computeCoinControlSummary(const interfaces::WalletCoinControl& /*selection*/,
                                                             const std::vector<int64_t>& /*recipient_amounts*/,
                                                             bool /*subtract_fee_from_amount*/) override
    {
        return {};
    }
    unsigned int getMaxConsolidationInputs() override { return 0; }
    interfaces::SendCoinsResult sendCoins(const std::vector<interfaces::WalletSendRecipient>& /*recipients*/,
                                          const std::optional<interfaces::WalletCoinControl>& /*coin_control*/,
                                          int64_t /*accepted_fee*/) override
    {
        return {};
    }
    bool backupWallet(const std::string& /*dest*/) override { return false; }
    bool backupConfigFile(const std::string& /*dest*/) override { return false; }
    interfaces::MessageSignStatus signMessage(const std::string& /*address*/, const std::string& /*message*/,
                                              std::string& /*signature_out*/) override
    {
        return {};
    }
    interfaces::MessageVerifyStatus verifyMessage(const std::string& /*address*/, const std::string& /*message*/,
                                                  const std::vector<unsigned char>& /*signature*/) override
    {
        return {};
    }
    std::vector<interfaces::WalletAddress> getAddresses() override { return {}; }
    bool getAddressLabel(const std::string& /*address*/, std::string& /*label_out*/) override
    {
        ++m_address_label_calls;
        return false;
    }
    bool isMine(const std::string& /*address*/) override { return false; }
    void setAddressBook(const std::string& /*address*/, const std::string& /*label*/) override {}
    bool delAddressBook(const std::string& /*address*/) override { return false; }
    bool getNewReceiveAddress(std::string& /*address_out*/) override { return false; }
    bool getNewReceiveAddressWithLabel(const std::string& /*label*/, std::string& /*address_out*/) override
    {
        return false;
    }
    std::vector<std::string> getUnbookedReceiveAddresses() override { return {}; }

    // The subscription callbacks are dropped, as in interfacefakes.h.
    std::unique_ptr<interfaces::Handler> handleStatusChanged(StatusChangedFn /*fn*/) override
    {
        return interfaces::MakeCleanupHandler([] {});
    }
    std::unique_ptr<interfaces::Handler> handleAddressBookChanged(AddressBookChangedFn /*fn*/) override
    {
        return interfaces::MakeCleanupHandler([] {});
    }
    std::unique_ptr<interfaces::Handler> handleTransactionChanged(TransactionChangedFn /*fn*/) override
    {
        return interfaces::MakeCleanupHandler([] {});
    }

private:
    //! Every balance read: waits on the balance latch, then records its thread.
    void BalanceRead()
    {
        if (m_balance_latch) m_balance_latch->wait();
        m_balance_thread = std::this_thread::get_id();
    }

    CAmount getTransactionFeeRate() override { return 0; }
    std::vector<std::string> getPreEncryptionBackups() override { return {}; }
    bool beginElevation(const SecureString& /*passphrase*/, CapabilityKind /*kind*/) override { return true; }
    void endElevation() override {}
    AutoUnlockSetupResult setAutoUnlockSecret(const SecureString&) override { return AutoUnlockSetupResult::Unsupported; }
    AutoUnlockSetupResult clearAutoUnlockSecret(const SecureString&) override { return AutoUnlockSetupResult::Unsupported; }
    AutoUnlockStoreStatus getAutoUnlockStatus() override { return {}; }
    std::unique_ptr<interfaces::FileSource> beginBackup(uint8_t, std::string&) override { return nullptr; }
    std::unique_ptr<interfaces::FileSource> beginConsoleDownload(const std::string&, const std::vector<std::string>&,
                                                                 std::string&) override { return nullptr; }
    std::unique_ptr<interfaces::FileSink> beginConsoleUpload(const std::string&, const std::vector<std::string>&,
                                                             uint64_t, std::string&) override { return nullptr; }
};

//! Fake interfaces::WalletTxSource: serves canned rows per view and records
//! the view registrations and limits, with the calling thread of each kind of
//! call. The records are held under a mutex: setViewLimit can run on a worker
//! thread while getRows runs on the GUI thread.
class QmlFakeWalletTxSource : public interfaces::WalletTxSource
{
public:
    //! Waited on at the start of setViewLimit when set.
    FakeLatch* m_set_view_limit_latch{nullptr};

    //! The rows getRows returns for a view.
    void setRows(int view_id, std::vector<TransactionRecord> rows)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_rows[view_id] = std::move(rows);
    }

    int registerViewCalls() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_register_view_calls;
    }
    int unregisterViewCalls() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_unregister_view_calls;
    }
    //! The views unregisterView was called for, in order.
    std::vector<int> unregisteredViews() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_unregistered_views;
    }
    int setViewLimitCalls() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_set_view_limit_calls;
    }
    //! The limits of the setViewLimit calls, in order.
    std::vector<int> viewLimits() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_view_limits;
    }
    //! The views of the setViewLimit calls, in order.
    std::vector<int> viewLimitViews() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_view_limit_views;
    }
    std::thread::id registerViewThread() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_register_view_thread;
    }
    std::thread::id getRowsThread() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_get_rows_thread;
    }
    std::thread::id setViewLimitThread() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_set_view_limit_thread;
    }
    std::thread::id unregisterViewThread() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_unregister_view_thread;
    }
    //! Clears every recorded call (the canned rows stay).
    void clearRecords()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_register_view_calls = 0;
        m_unregister_view_calls = 0;
        m_set_view_limit_calls = 0;
        m_unregistered_views.clear();
        m_view_limits.clear();
        m_view_limit_views.clear();
    }

    void registerView(int /*view_id*/, GRC::FilterSpec /*filter*/, int /*sort_column*/, int /*sort_order*/) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_register_view_calls;
        m_register_view_thread = std::this_thread::get_id();
    }
    void unregisterView(int view_id) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_unregister_view_calls;
        m_unregistered_views.push_back(view_id);
        m_unregister_view_thread = std::this_thread::get_id();
    }
    void setViewSort(int /*view_id*/, int /*sort_column*/, int /*sort_order*/) override {}
    void setViewFilter(int /*view_id*/, GRC::FilterSpec /*filter*/) override {}
    void setViewLimit(int view_id, int limit) override
    {
        if (m_set_view_limit_latch) m_set_view_limit_latch->wait();
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_set_view_limit_calls;
        m_view_limit_views.push_back(view_id);
        m_view_limits.push_back(limit);
        m_set_view_limit_thread = std::this_thread::get_id();
    }
    GRC::RowsResult getRows(int view_id, int /*first*/, int /*count*/) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_get_rows_thread = std::this_thread::get_id();
        GRC::RowsResult result;
        const auto it = m_rows.find(view_id);
        if (it != m_rows.end()) result.records = it->second;
        result.total_accepted = static_cast<int>(result.records.size());
        return result;
    }
    GRC::RowsResult getAllRows(int view_id) override { return getRows(view_id, 0, -1); }
    int rowForKey(int /*view_id*/, const uint256& /*hash*/, int /*idx*/) override { return -1; }
    GRC::WalletTxDetail getRowDetail(const uint256& /*hash*/, int /*idx*/) override { return {}; }
    void prime(bool /*limit_enabled*/, int64_t /*limit_time*/) override {}
    std::vector<GRC::WalletEvent> drainEvents(std::size_t /*max_batch*/) override { return {}; }
    void noteAddressBookChanged(const std::string& /*address*/, const std::string& /*label*/) override {}

private:
    mutable std::mutex m_mutex;
    std::map<int, std::vector<TransactionRecord>> m_rows;
    int m_register_view_calls{0};
    int m_unregister_view_calls{0};
    int m_set_view_limit_calls{0};
    std::vector<int> m_unregistered_views;
    std::vector<int> m_view_limits;
    std::vector<int> m_view_limit_views;
    std::thread::id m_register_view_thread{};
    std::thread::id m_get_rows_thread{};
    std::thread::id m_set_view_limit_thread{};
    std::thread::id m_unregister_view_thread{};
};

//! Fake interfaces::VotingManager: a settable current poll title, with the
//! thread of the last currentPollTitle() call recorded and the calls counted;
//! currentPollTitle() can be held at its start on a FakeLatch. buildPollTable()
//! answers with the polls set for its flags; each call is recorded at its
//! start, can then be held on a FakeLatch, and can throw. submitVote() does the
//! same, and answers with the result set for it. The calls a new poll makes
//! answer with the values set for them. Everything else answers with an empty
//! default.
class QmlFakeVotingManager : public interfaces::VotingManager
{
public:
    //! One buildPollTable call.
    struct PollTableCall
    {
        int flags{0};
        std::thread::id thread{};
    };

    //! One submitVote call.
    struct VoteCall
    {
        std::string poll_txid;
        std::vector<uint8_t> choice_offsets;
        std::thread::id thread{};
    };

    //! Waited on in submitVote, after the call is recorded, when set.
    std::atomic<FakeLatch*> m_vote_latch{nullptr};

    //! Sets what submitVote answers.
    void setVoteResult(interfaces::VotingSubmitResult result)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_vote_result = std::move(result);
    }
    //! Called in submitVote after the latch when set; a test throws from it.
    void setVoteHook(std::function<void()> hook)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_vote_hook = std::move(hook);
    }
    //! A copy of the recorded submitVote calls.
    std::vector<VoteCall> voteCalls() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_vote_calls;
    }

    //! One submitPoll call.
    struct PollCall
    {
        interfaces::PollSubmission poll;
        std::thread::id thread{};
    };

    //! Waited on in estimatePollFee and in submitPoll, after the call is
    //! counted, when set.
    std::atomic<FakeLatch*> m_fee_latch{nullptr};
    std::atomic<FakeLatch*> m_poll_latch{nullptr};
    std::atomic<int> m_fee_calls{0};
    std::atomic<CAmount> m_poll_fee{0};
    std::atomic<bool> m_poll_v3{false};

    //! Sets what getPollTypes answers.
    void setPollTypes(std::vector<interfaces::PollTypeMeta> types)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_poll_types = std::move(types);
    }
    //! Called in getPollTypes and in estimatePollFee when set; a test throws
    //! from it.
    void setPollFormHook(std::function<void()> hook)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_poll_form_hook = std::move(hook);
    }
    //! Sets what submitPoll answers.
    void setPollResult(interfaces::VotingSubmitResult result)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_poll_result = std::move(result);
    }
    //! A copy of the recorded submitPoll calls.
    std::vector<PollCall> pollCalls() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_poll_calls;
    }

    //! Waited on in buildPollTable, after the call is recorded, when set.
    std::atomic<FakeLatch*> m_poll_table_latch{nullptr};

    //! Sets the polls buildPollTable answers for `flags`.
    void setPolls(int flags, std::vector<interfaces::PollTableItem> polls)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_polls[flags] = std::move(polls);
    }
    //! Called in buildPollTable after the latch when set; a test throws from it.
    void setPollTableHook(std::function<void()> hook)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_poll_table_hook = std::move(hook);
    }
    //! A copy of the recorded buildPollTable calls.
    std::vector<PollTableCall> pollTableCalls() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_poll_table_calls;
    }

    //! Waited on at the start of currentPollTitle when set.
    FakeLatch* m_current_poll_title_latch{nullptr};

    std::atomic<std::thread::id> m_current_poll_title_thread{};
    std::atomic<int> m_current_poll_title_calls{0};

    void setCurrentPollTitle(std::string title)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_current_poll_title = std::move(title);
    }

    std::vector<interfaces::PollTableItem> buildPollTable(int filter_flags) override
    {
        // Taken before the call is recorded, so a test that has seen the call
        // can set another latch for the next one.
        FakeLatch* const latch = m_poll_table_latch;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_poll_table_calls.push_back({filter_flags, std::this_thread::get_id()});
        }
        if (latch) latch->wait();
        std::function<void()> hook;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            hook = m_poll_table_hook;
        }
        if (hook) hook();
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_polls[filter_flags];
    }
    std::vector<interfaces::PollTypeMeta> getPollTypes() override
    {
        runPollFormHook();
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_poll_types;
    }
    bool pollV3Enabled() override { return m_poll_v3; }
    CAmount estimatePollFee() override
    {
        FakeLatch* const latch = m_fee_latch;
        ++m_fee_calls;
        if (latch) latch->wait();
        runPollFormHook();
        return m_poll_fee;
    }
    std::string currentPollTitle() override
    {
        if (m_current_poll_title_latch) m_current_poll_title_latch->wait();
        m_current_poll_title_thread = std::this_thread::get_id();
        ++m_current_poll_title_calls;
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_current_poll_title;
    }
    int64_t latestActivePollTime() override { return 0; }
    interfaces::VotingSubmitResult submitPoll(const interfaces::PollSubmission& poll) override
    {
        FakeLatch* const latch = m_poll_latch;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_poll_calls.push_back({poll, std::this_thread::get_id()});
        }
        if (latch) latch->wait();
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_poll_result;
    }
    interfaces::VotingSubmitResult submitVote(const std::string& poll_txid,
                                              const std::vector<uint8_t>& choice_offsets) override
    {
        FakeLatch* const latch = m_vote_latch;
        std::function<void()> hook;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_vote_calls.push_back({poll_txid, choice_offsets, std::this_thread::get_id()});
            hook = m_vote_hook;
        }
        if (latch) latch->wait();
        if (hook) hook();
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_vote_result;
    }
    std::unique_ptr<interfaces::Handler> handleNewPollReceived(interfaces::NewPollReceivedFn /*fn*/) override
    {
        return interfaces::MakeCleanupHandler([] {});
    }
    std::unique_ptr<interfaces::Handler> handleNewVoteReceived(interfaces::NewVoteReceivedFn /*fn*/) override
    {
        return interfaces::MakeCleanupHandler([] {});
    }

private:
    void runPollFormHook()
    {
        std::function<void()> hook;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            hook = m_poll_form_hook;
        }
        if (hook) hook();
    }

    mutable std::mutex m_mutex;
    std::string m_current_poll_title;
    std::vector<interfaces::PollTypeMeta> m_poll_types;
    std::function<void()> m_poll_form_hook;
    interfaces::VotingSubmitResult m_poll_result;
    std::vector<PollCall> m_poll_calls;
    std::map<int, std::vector<interfaces::PollTableItem>> m_polls;
    std::vector<PollTableCall> m_poll_table_calls;
    std::function<void()> m_poll_table_hook;
    interfaces::VotingSubmitResult m_vote_result;
    std::vector<VoteCall> m_vote_calls;
    std::function<void()> m_vote_hook;
};

//! Fake interfaces::MRC: empty defaults.
class QmlFakeMRC : public interfaces::MRC
{
public:
    interfaces::MRCSnapshot snapshot(CAmount /*fee_boost*/, bool /*wallet_locked*/,
                                     bool /*researcher_eligible*/) override
    {
        return {};
    }
    interfaces::MRCSubmitResult submit(CAmount /*fee_boost*/, bool /*wallet_locked*/) override { return {}; }
    bool isOutOfSync() override { return false; }
    std::unique_ptr<interfaces::Handler> handleMRCChanged(interfaces::MRCChangedFn /*fn*/) override
    {
        return interfaces::MakeCleanupHandler([] {});
    }

    interfaces::MRCSubmitResult submitConfirmed(CAmount, bool, CAmount, CAmount) override { return {}; }
};

//! A QmlFakeWallet whose lock state, passphrase, capability and send results
//! are scripted, and which logs every call of the methods the passphrase and
//! send paths make (with the calling thread), so a test can check which calls
//! were made, in which order and on which thread. Every member can be used from
//! a test thread while another thread calls the fake. A call can be held on a
//! FakeLatch, and each logged method can be scripted to throw.
//!
//! It answers as the real wallet does where the callers depend on it: there is
//! one capability slot, which beginElevation replaces and endElevation empties
//! whichever capability is in it; a locked wallet is unlocked for staking only
//! until its capability ends; and an encrypted wallet that is not fully
//! unlocked sends only under a Send capability, and never while it is locked.
class ScriptedWallet : public QmlFakeWallet
{
public:
    enum class Method {
        GetLockState,
        UnlockWallet,
        ElevateWallet,
        LockWallet,
        RestrictToStakingOnly,
        BeginElevation,
        EndElevation,
        FeeRate,
        SendCoins,
        Op,
    };

    //! One logged call. The passphrase and its capacity are set for
    //! unlockWallet, elevateWallet and beginElevation, the staking flag for the
    //! first and the kind for the last; the recipients, the coin control and
    //! the accepted fee for sendCoins.
    struct Call {
        Method method;
        std::thread::id thread;
        bool staking_only{false};
        std::size_t capacity{0};
        std::string passphrase;
        std::optional<CapabilityKind> kind;
        std::vector<interfaces::WalletSendRecipient> recipients;
        std::optional<interfaces::WalletCoinControl> coin_control;
        int64_t accepted_fee{0};
    };

    //! What a method with a throw switch set throws, after logging.
    enum class ThrowKind { None, Runtime, NonStd };

    // Optional latches, waited on when set: getLockState at its start,
    // beginElevation, endElevation and getTransactionFeeRate after logging,
    // sendCoins from the call m_send_latch_from on (zero-based).
    std::atomic<FakeLatch*> m_read_latch{nullptr};
    std::atomic<FakeLatch*> m_begin_latch{nullptr};
    std::atomic<FakeLatch*> m_end_latch{nullptr};
    std::atomic<FakeLatch*> m_fee_rate_latch{nullptr};
    std::atomic<FakeLatch*> m_send_latch{nullptr};
    std::atomic<int> m_send_latch_from{0};

    //! beginElevation waits on its latch to the end, as a check already under
    //! way does. Otherwise the caller's cancel ends the wait, and the
    //! passphrase is not checked.
    std::atomic<bool> m_ignore_cancel{false};
    //! Set when beginElevation found its caller's cancel requested while it
    //! waited on its latch.
    std::atomic<bool> m_saw_cancel{false};

    //! What getTransactionFeeRate returns.
    std::atomic<CAmount> m_fee_rate{100000};

    //! Logs an Op entry with the calling thread: a test's posted operation
    //! calls it, so the log shows where the operation ran among the wallet
    //! calls.
    void recordOp()
    {
        Call call{};
        call.method = Method::Op;
        call.thread = std::this_thread::get_id();
        Log(std::move(call));
    }

    //! Every call so far, in order.
    std::vector<Call> log() const
    {
        std::lock_guard<std::mutex> lock(m_log_mutex);
        return m_log;
    }
    int lockStateCalls() const { return Count(Method::GetLockState); }
    int unlockCalls() const { return Count(Method::UnlockWallet); }
    int elevateCalls() const { return Count(Method::ElevateWallet); }
    int lockCalls() const { return Count(Method::LockWallet); }
    int restrictCalls() const { return Count(Method::RestrictToStakingOnly); }
    int beginCalls() const { return Count(Method::BeginElevation); }
    int endCalls() const { return Count(Method::EndElevation); }
    int feeRateCalls() const { return Count(Method::FeeRate); }
    int sendCalls() const { return Count(Method::SendCoins); }
    int opCalls() const { return Count(Method::Op); }

    //! Sets the lock state (crypted, locked, unlocked for staking only).
    void setLockState(bool crypted, bool locked, bool staking_only)
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_lock_state = interfaces::WalletLockState{};
        m_lock_state.crypted = crypted;
        m_lock_state.locked = locked;
        m_lock_state.unlocked_for_staking_only = staking_only;
    }
    interfaces::WalletLockState lockState() const
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        return m_lock_state;
    }
    //! After the next getLockState, the state becomes `next`; that read
    //! itself returns the state before the change.
    void flipAfterNextRead(interfaces::WalletLockState next)
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_flip = next;
    }

    void setPassphrase(std::string passphrase)
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_passphrase = std::move(passphrase);
    }
    std::string passphrase() const
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        return m_passphrase;
    }

    //! The kind of the capability in the slot, if there is one.
    std::optional<CapabilityKind> capability() const
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        return m_capability;
    }
    //! The capability passes its deadline. The unlock it made for itself, if it
    //! made one, ends with it.
    void expireCapability()
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        EndCapabilityLocked();
    }

    //! The results the next sendCoins calls return, in order.
    void scriptSend(std::vector<interfaces::SendCoinsResult> results)
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_send_results.assign(results.begin(), results.end());
    }
    //! The next sendCoins that is let through commits, and the wallet locks
    //! during the commit, whatever its scripted result says.
    void commitAndLockOnNextSend()
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_commit_and_lock = true;
    }
    //! The sendCoins calls that committed: those that returned OK, and the one
    //! commitAndLockOnNextSend() asked for.
    int commits() const
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        return m_commits;
    }

    //! Makes `method` throw after logging: a std::runtime_error carrying
    //! `text`, or a non-standard exception. ThrowKind::None clears it.
    void setThrow(Method method, ThrowKind kind, std::string text = {})
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_throws[method] = std::make_pair(kind, std::move(text));
    }

    //! Logs, waits on the read latch, reads the state, then applies a
    //! one-shot change set by flipAfterNextRead. It does not call
    //! QmlFakeWallet::getLockState.
    interfaces::WalletLockState getLockState() override
    {
        Call call{};
        call.method = Method::GetLockState;
        call.thread = std::this_thread::get_id();
        Log(std::move(call));
        if (FakeLatch* latch = m_read_latch.load()) latch->wait();
        MaybeThrow(Method::GetLockState);
        std::lock_guard<std::mutex> lock(m_state_mutex);
        const interfaces::WalletLockState state = m_lock_state;
        if (m_flip) {
            m_lock_state = *m_flip;
            m_flip.reset();
        }
        return state;
    }

    //! The right passphrase without staking_only unlocks fully; with
    //! staking_only it leaves the state alone and returns whether the
    //! passphrase is right; a wrong one returns false.
    bool unlockWallet(const SecureString& passphrase, bool staking_only) override
    {
        Call call = PassphraseCall(Method::UnlockWallet, passphrase);
        call.staking_only = staking_only;
        const std::string given = call.passphrase;
        Log(std::move(call));
        MaybeThrow(Method::UnlockWallet);
        std::lock_guard<std::mutex> lock(m_state_mutex);
        const bool right = given == m_passphrase;
        if (!right) return false;
        if (staking_only) return true;
        m_lock_state.crypted = true;
        m_lock_state.locked = false;
        m_lock_state.unlocked_for_staking_only = false;
        return true;
    }

    //! Always refused, as the real wallet refuses it.
    bool elevateWallet(const SecureString& passphrase) override
    {
        Log(PassphraseCall(Method::ElevateWallet, passphrase));
        MaybeThrow(Method::ElevateWallet);
        return false;
    }

    //! Locks a crypted wallet (true); an unencrypted one is left alone
    //! (false). A capability in the slot stays. It does not call the
    //! QmlFakeWallet base.
    bool lockWallet() override
    {
        Call call{};
        call.method = Method::LockWallet;
        call.thread = std::this_thread::get_id();
        Log(std::move(call));
        MaybeThrow(Method::LockWallet);
        return LockNow();
    }

    //! As lockWallet(), for a test to lock the wallet by something other than
    //! the code under test; it is not logged.
    bool LockNow()
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        return LockLocked();
    }

    //! A fully unlocked wallet is narrowed to staking only (true), and anything
    //! else is false.
    bool restrictToStakingOnly() override
    {
        Call call{};
        call.method = Method::RestrictToStakingOnly;
        call.thread = std::this_thread::get_id();
        Log(std::move(call));
        MaybeThrow(Method::RestrictToStakingOnly);
        std::lock_guard<std::mutex> lock(m_state_mutex);
        const bool full = m_lock_state.crypted && !m_lock_state.locked && !m_lock_state.unlocked_for_staking_only;
        if (!full) return false;
        m_lock_state.unlocked_for_staking_only = true;
        return true;
    }

    //! The right passphrase puts a capability of `kind` in the slot, unlocking a
    //! locked wallet for staking only first. Any capability already there ends,
    //! also when the passphrase is refused.
    bool beginElevation(const SecureString& passphrase, CapabilityKind kind) override
    {
        Call call = PassphraseCall(Method::BeginElevation, passphrase);
        call.kind = kind;
        const std::string given = call.passphrase;
        Log(std::move(call));
        if (FakeLatch* latch = m_begin_latch.load()) {
            for (int i = 0; i < 30000 && !latch->open; ++i) {
                if (PassphraseAttemptCancel::Requested()) {
                    m_saw_cancel = true;
                    if (!m_ignore_cancel) break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        MaybeThrow(Method::BeginElevation);
        std::lock_guard<std::mutex> lock(m_state_mutex);
        EndCapabilityLocked();
        if (m_saw_cancel && !m_ignore_cancel) return false;
        if (!m_lock_state.crypted) return true;
        if (given != m_passphrase) return false;
        m_relock_with_capability = m_lock_state.locked;
        if (m_lock_state.locked) {
            m_lock_state.locked = false;
            m_lock_state.unlocked_for_staking_only = true;
        }
        m_capability = kind;
        return true;
    }

    void endElevation() override
    {
        Call call{};
        call.method = Method::EndElevation;
        call.thread = std::this_thread::get_id();
        Log(std::move(call));
        if (FakeLatch* latch = m_end_latch.load()) latch->wait();
        MaybeThrow(Method::EndElevation);
        std::lock_guard<std::mutex> lock(m_state_mutex);
        EndCapabilityLocked();
    }

    CAmount getTransactionFeeRate() override
    {
        Call call{};
        call.method = Method::FeeRate;
        call.thread = std::this_thread::get_id();
        Log(std::move(call));
        if (FakeLatch* latch = m_fee_rate_latch.load()) latch->wait();
        MaybeThrow(Method::FeeRate);
        return m_fee_rate;
    }

    //! An encrypted wallet that is locked, or that is unlocked for staking only
    //! with no Send capability, returns WalletUnlockedForStakingOnly and leaves
    //! the script alone. Otherwise the next scripted result is returned; past
    //! the end of the script, a default SendCoinsResult
    //! (TransactionCreationFailed).
    interfaces::SendCoinsResult sendCoins(const std::vector<interfaces::WalletSendRecipient>& recipients,
                                          const std::optional<interfaces::WalletCoinControl>& coin_control,
                                          int64_t accepted_fee) override
    {
        Call call{};
        call.method = Method::SendCoins;
        call.thread = std::this_thread::get_id();
        call.recipients = recipients;
        call.coin_control = coin_control;
        call.accepted_fee = accepted_fee;
        const int index = Log(std::move(call));
        FakeLatch* latch = m_send_latch.load();
        if (latch && index >= m_send_latch_from.load()) latch->wait();
        MaybeThrow(Method::SendCoins);
        std::lock_guard<std::mutex> lock(m_state_mutex);
        interfaces::SendCoinsResult result;
        const bool authorised =
            !m_lock_state.crypted ||
            (!m_lock_state.locked &&
             (!m_lock_state.unlocked_for_staking_only || m_capability == CapabilityKind::Send));
        if (!authorised) {
            result.status = interfaces::SendCoinsStatus::WalletUnlockedForStakingOnly;
            return result;
        }
        if (!m_send_results.empty()) {
            result = m_send_results.front();
            m_send_results.pop_front();
        }
        if (result.status == interfaces::SendCoinsStatus::OK || m_commit_and_lock) ++m_commits;
        if (m_commit_and_lock) {
            m_commit_and_lock = false;
            LockLocked();
        }
        return result;
    }

private:
    static Call PassphraseCall(Method method, const SecureString& passphrase)
    {
        Call call{};
        call.method = method;
        call.thread = std::this_thread::get_id();
        call.capacity = passphrase.capacity();
        call.passphrase.assign(passphrase.begin(), passphrase.end());
        return call;
    }

    // The two below are called with m_state_mutex held.
    bool LockLocked()
    {
        if (!m_lock_state.crypted) return false;
        m_lock_state.locked = true;
        m_lock_state.unlocked_for_staking_only = false;
        return true;
    }
    void EndCapabilityLocked()
    {
        if (!m_capability) return;
        m_capability.reset();
        if (m_relock_with_capability) LockLocked();
        m_relock_with_capability = false;
    }

    //! Appends `call` to the log and returns how many calls of its method came
    //! before it. The log lock is released before the caller waits on a latch.
    int Log(Call call)
    {
        std::lock_guard<std::mutex> lock(m_log_mutex);
        int before = 0;
        for (const Call& logged : m_log) {
            if (logged.method == call.method) ++before;
        }
        m_log.push_back(std::move(call));
        return before;
    }

    int Count(Method method) const
    {
        std::lock_guard<std::mutex> lock(m_log_mutex);
        int count = 0;
        for (const Call& logged : m_log) {
            if (logged.method == method) ++count;
        }
        return count;
    }

    void MaybeThrow(Method method)
    {
        ThrowKind kind = ThrowKind::None;
        std::string text;
        {
            std::lock_guard<std::mutex> lock(m_state_mutex);
            const auto it = m_throws.find(method);
            if (it == m_throws.end()) return;
            kind = it->second.first;
            text = it->second.second;
        }
        if (kind == ThrowKind::Runtime) throw std::runtime_error(text);
        if (kind == ThrowKind::NonStd) throw 1;
    }

    mutable std::mutex m_log_mutex;
    std::vector<Call> m_log;

    //! Guards QmlFakeWallet::m_lock_state and every scripted value below.
    mutable std::mutex m_state_mutex;
    std::optional<interfaces::WalletLockState> m_flip;
    std::string m_passphrase;
    std::optional<CapabilityKind> m_capability;
    //! The capability in the slot unlocked the wallet, which locks again when
    //! it ends.
    bool m_relock_with_capability{false};
    std::deque<interfaces::SendCoinsResult> m_send_results;
    bool m_commit_and_lock{false};
    int m_commits{0};
    std::map<Method, std::pair<ThrowKind, std::string>> m_throws;
};

} // namespace qt_test

#endif // BITCOIN_QT_TEST_MODELFAKES_H
