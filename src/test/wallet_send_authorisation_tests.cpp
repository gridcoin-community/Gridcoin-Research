// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

//!
//! \file wallet_send_authorisation_tests.cpp
//! \brief What interfaces::Wallet::sendCoins reports when an encrypted wallet's
//! authorisation runs out, on the regtest fixture chain.
//!
//! A send can lose its authorisation: its Send capability passes its
//! deadline, or the wallet locks before or during the build. The status then
//! says that the wallet needs its passphrase and that nothing was committed. An
//! exception from the commit keeps the status that promises neither, and so
//! does a build that throws while the wallet is still authorised.
//!

#include "chain.h"
#include "consensus/consensus.h"
#include "interfaces/wallet.h"
#include "key.h"
#include "key_io.h"
#include "logging.h"
#include "primitives/block.h"
#include "scheduler.h"
#include "test/chain_setup.h"
#include "test/mock_wallet_db.h"
#include "test/staking_test_peers.h"
#include "test/state_guard.h"
#include "txmempool.h"
#include "util/time.h"
#include "validation.h"
#include "validationinterface.h"
#include "wallet/capability.h"
#include "wallet/wallet.h"

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using interfaces::SendCoinsStatus;

namespace {

const CAmount BASE_FEE = MIN_TX_FEE * 10;
const CAmount FUNDED = 1000 * COIN;

//! The suite's chain, with one coin for the key every case's wallet holds,
//! mined ten deep before the first case. A case never mines, and the mempool is
//! put back after each, so every case finds the coin unspent.
struct FundedKey
{
    grc_test::RegtestChainSetup chain;
    CKey key;

    FundedKey();
    ~FundedKey();
};

FundedKey* g_funded = nullptr;

FundedKey::FundedKey()
{
    key.MakeNewKey(true);

    CScript script;
    script.SetDestination(key.GetPubKey().GetID());

    const std::vector<COutPoint> premine = grc_test::SpendablePremineOutputs();
    BOOST_REQUIRE(!premine.empty());

    const COutPoint& out = premine.back();
    const CTransaction& coinbase = grc_test::PremineCoinbase();

    CMutableTransaction mtx;
    mtx.nTime = static_cast<unsigned int>(grc_test::FixtureTxTime());
    mtx.vin.resize(1);
    mtx.vin[0].prevout = out;
    mtx.vout.emplace_back(FUNDED, script);
    mtx.vout.emplace_back(coinbase.vout[out.n].nValue - FUNDED - BASE_FEE, grc_test::PremineScript());
    BOOST_REQUIRE(mtx.vout[1].nValue > 0);
    BOOST_REQUIRE(SignSignature(grc_test::PremineKeystore(), coinbase, mtx, 0));

    const CTransaction tx(mtx);
    grc_test::AddToMempool(tx, BASE_FEE);

    // The fixture wallet owns the premine, so it must see the spend: otherwise
    // the staker can pick the same output as its kernel.
    {
        LOCK2(cs_main, pwalletMain->cs_wallet);
        pwalletMain->AddToWalletIfInvolvingMe(tx, nullptr, true);
    }

    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(grc_test::CreateAndProcessBlock(block, err), "could not mine: " << err);
    BOOST_REQUIRE_MESSAGE(std::any_of(block.vtx.begin(), block.vtx.end(),
                                      [&](const CTransaction& mined) { return mined.GetHash() == tx.GetHash(); }),
                          "the funding transaction was not mined");

    // A coin from elsewhere passes the first coin-selection tier at ten deep.
    const int funded_height = WITH_LOCK(cs_main, return nBestHeight);

    for (int i = 0; i < 20 && WITH_LOCK(cs_main, return nBestHeight) < funded_height + 9; ++i) {
        BOOST_REQUIRE_MESSAGE(grc_test::CreateAndProcessBlock(block, err), "could not mine: " << err);
    }

    BOOST_REQUIRE_GE(WITH_LOCK(cs_main, return nBestHeight), funded_height + 9);

    g_funded = this;
}

FundedKey::~FundedKey()
{
    g_funded = nullptr;
}

//! Per case: the mempool, the clock and the configured fee put back, and an
//! encrypted wallet that holds the funded key, left locked, behind the interface
//! the GUI uses.
//!
//! The wallet has a file name because CommitTransaction writes the new
//! transaction through a CWalletDB. It is encrypted as an in-memory wallet: on a
//! file-backed one EncryptWallet rewrites wallet.dat, which the mocked database
//! of this binary refuses. MockWalletDbScope keeps its records, the key pool's
//! included, from every other wallet of the binary.
struct SendCase
{
    static inline const SecureString PASSPHRASE{"send-authorisation-test"};
    static inline const std::string WALLET_FILE{"wallet_send_authorisation.dat"};

    grc_test::MempoolStateGuard m_state;
    grc_test::TransactionFeeGuard m_fee{BASE_FEE};
    grc_test::ForcedArgGuard m_pool_size{"keypool", "2"};
    grc_test::MockWalletDbScope m_db{WALLET_FILE};
    CWallet wallet{WALLET_FILE};
    //! A capability begun on a locked wallet needs a scheduler to time the
    //! unlock. After the wallet, which its tasks touch.
    grc_test::SchedulerForThisCase m_scheduler;
    std::unique_ptr<interfaces::Wallet> client{interfaces::MakeWallet(&wallet)};
    interfaces::WalletSendRecipient recipient;

    SendCase()
    {
        BOOST_REQUIRE(g_funded != nullptr);
        BOOST_REQUIRE(m_db.isolated());

        {
            LOCK2(cs_main, wallet.cs_wallet);
            BOOST_REQUIRE(wallet.AddKey(g_funded->key));
        }

        wallet.fFileBacked = false;
        const bool encrypted = wallet.EncryptWallet(PASSPHRASE);
        wallet.fFileBacked = true;
        BOOST_REQUIRE(encrypted);

        wallet.ScanForWalletTransactions(pindexGenesisBlock, true);
        wallet.Lock();
        BOOST_REQUIRE(wallet.IsLocked());
        BOOST_REQUIRE_EQUAL(wallet.GetBalance(), FUNDED);

        CKey payee;
        payee.MakeNewKey(true);
        recipient.address = EncodeDestination(payee.GetPubKey().GetID());
        recipient.amount = 10 * COIN;
    }

    ~SendCase() { wallet.Lock(); }

    void UnlockFor(UnlockScope scope)
    {
        wallet.Lock();
        BOOST_REQUIRE(wallet.Unlock(PASSPHRASE, scope));
        BOOST_REQUIRE(wallet.GetUnlockScope() == scope);
    }

    bool Begin() { return client->beginElevation(PASSPHRASE, CapabilityKind::Send); }

    //! Ends what is left of the first capability, then begins another, as the
    //! GUI does. The random generator repeats its draws in this binary, so a
    //! second capability that displaced the first would have the same id and
    //! end with it.
    bool BeginAgain()
    {
        client->endElevation();
        return Begin();
    }

    SendCoinsStatus Send() { return client->sendCoins({recipient}, std::nullopt, 0).status; }

    //! Moves the clock past the deadline of a capability begun now or earlier.
    static void PassTheDeadline()
    {
        SetMockTime(GetTime() + CapabilityTtl(CapabilityKind::Send).count() + 1);
    }

    int WalletTxCount() const { return client->getNumTransactions(); }
};

//! The mempool and the wallet hold what they held when this was made.
struct NothingCommitted
{
    const SendCase& fx;
    const size_t mempool_size{mempool.size()};
    const int wallet_size{fx.WalletTxCount()};

    explicit NothingCommitted(const SendCase& fx_in) : fx(fx_in) {}

    void Check() const
    {
        BOOST_CHECK_EQUAL(mempool.size(), mempool_size);
        BOOST_CHECK_EQUAL(fx.WalletTxCount(), wallet_size);
    }
};

//! Locks the wallet as a transaction enters the mempool, then throws: the
//! commit has recorded the transaction by then.
class LockAndThrowOnMempoolAdd final : public CValidationInterface
{
public:
    explicit LockAndThrowOnMempoolAdd(CWallet& wallet) : m_wallet(wallet)
    {
        // The signals are inert in this binary until a scheduler is registered.
        // This one is emitted synchronously, so the scheduler never has to run.
        GetMainSignals().RegisterBackgroundSignalScheduler(m_scheduler);
        RegisterValidationInterface(this);
    }

    ~LockAndThrowOnMempoolAdd()
    {
        UnregisterValidationInterface(this);
        GetMainSignals().UnregisterBackgroundSignalScheduler();
    }

    int m_calls{0};

protected:
    void TransactionAddedToMempool(const CTransactionRef&) override
    {
        ++m_calls;
        m_wallet.Lock();
        throw std::runtime_error("the commit failed");
    }

private:
    CWallet& m_wallet;
    CScheduler m_scheduler;
};

//! Locks the wallet from another thread at the first log line that contains a
//! needle, and holds the logging thread until the lock is done. Neither
//! CWallet::Lock() nor this helper writes to the log, whose mutex is held.
class LockAtLogLine
{
public:
    LockAtLogLine(CWallet& wallet, std::string needle)
        : m_callback(LogInstance().PushBackCallback([this, &wallet, needle = std::move(needle)](const std::string& s) {
              if (m_fired || s.find(needle) == std::string::npos) return;
              m_fired = true;
              std::thread([&wallet] { wallet.Lock(); }).join();
          }))
    {
    }

    ~LockAtLogLine() { LogInstance().DeleteCallback(m_callback); }
    LockAtLogLine(const LockAtLogLine&) = delete;
    LockAtLogLine& operator=(const LockAtLogLine&) = delete;

    bool Fired() const { return m_fired; }

private:
    bool m_fired{false};
    std::list<std::function<void(const std::string&)>>::iterator m_callback;
};

//! Collects the log lines that contain a needle.
class CapturedLogLines
{
public:
    std::vector<std::string> m_lines;

    explicit CapturedLogLines(std::string needle)
        : m_callback(LogInstance().PushBackCallback([this, needle = std::move(needle)](const std::string& s) {
              if (s.find(needle) != std::string::npos) m_lines.push_back(s);
          }))
    {
    }

    ~CapturedLogLines() { LogInstance().DeleteCallback(m_callback); }
    CapturedLogLines(const CapturedLogLines&) = delete;
    CapturedLogLines& operator=(const CapturedLogLines&) = delete;

private:
    std::list<std::function<void(const std::string&)>>::iterator m_callback;
};

//! Turns a log category on for a scope, and off again if it was off.
class LogCategoryForThisCase
{
public:
    explicit LogCategoryForThisCase(BCLog::LogFlags flag) : m_flag(flag), m_was_on(LogInstance().WillLogCategory(flag))
    {
        LogInstance().EnableCategory(m_flag);
    }

    ~LogCategoryForThisCase()
    {
        if (!m_was_on) LogInstance().DisableCategory(m_flag);
    }

    LogCategoryForThisCase(const LogCategoryForThisCase&) = delete;
    LogCategoryForThisCase& operator=(const LogCategoryForThisCase&) = delete;

private:
    const BCLog::LogFlags m_flag;
    const bool m_was_on;
};

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(wallet_send_authorisation_tests, *boost::unit_test::fixture<FundedKey>())

//! Unlocked for staking, and the capability passes its deadline.
BOOST_AUTO_TEST_CASE(an_expired_capability_on_a_staking_only_wallet_is_reported)
{
    SendCase fx;
    fx.UnlockFor(UnlockScope::StakingOnly);
    BOOST_REQUIRE(fx.Begin());
    fx.PassTheDeadline();

    const NothingCommitted before(fx);
    BOOST_CHECK(fx.Send() == SendCoinsStatus::WalletUnlockedForStakingOnly);
    BOOST_CHECK(fx.wallet.IsUnlockedForStakingOnly());
    before.Check();

    // The same call goes through once the passphrase is given again.
    BOOST_REQUIRE(fx.BeginAgain());
    BOOST_CHECK_EQUAL(static_cast<int>(fx.Send()), static_cast<int>(SendCoinsStatus::OK));
    BOOST_CHECK_EQUAL(mempool.size(), before.mempool_size + 1);
}

//! Locked, so that the capability made its own unlock, and both have ended.
BOOST_AUTO_TEST_CASE(an_expired_capability_on_a_locked_wallet_is_reported)
{
    SendCase fx;
    BOOST_REQUIRE(fx.Begin());
    BOOST_REQUIRE(fx.wallet.IsUnlockedForStakingOnly());
    fx.PassTheDeadline();
    // As the timer of the capability's unlock does.
    BOOST_REQUIRE(fx.wallet.Lock());

    const NothingCommitted before(fx);
    BOOST_CHECK(fx.Send() == SendCoinsStatus::WalletUnlockedForStakingOnly);
    BOOST_CHECK(fx.client->getLockState().locked);
    before.Check();

    BOOST_REQUIRE(fx.BeginAgain());
    BOOST_CHECK_EQUAL(static_cast<int>(fx.Send()), static_cast<int>(SendCoinsStatus::OK));
    BOOST_CHECK_EQUAL(mempool.size(), before.mempool_size + 1);
}

//! An exception from the commit. The wallet is locked by then, but the
//! transaction is recorded and in the mempool, so the status must not say that
//! nothing was committed.
BOOST_AUTO_TEST_CASE(a_commit_that_throws_is_not_reported_as_a_lost_authorisation)
{
    SendCase fx;
    fx.UnlockFor(UnlockScope::StakingOnly);
    BOOST_REQUIRE(fx.Begin());

    const NothingCommitted before(fx);
    {
        LockAndThrowOnMempoolAdd thrower(fx.wallet);
        const SendCoinsStatus status = fx.Send();
        BOOST_REQUIRE_EQUAL(thrower.m_calls, 1);
        BOOST_CHECK(status == SendCoinsStatus::TransactionCreationFailed);
    }
    BOOST_CHECK(fx.wallet.IsLocked());
    BOOST_CHECK_EQUAL(mempool.size(), before.mempool_size + 1);
    BOOST_CHECK_EQUAL(fx.WalletTxCount(), before.wallet_size + 1);
}

//! The wallet locks between the builder's own check and the change key, and the
//! key pool then throws.
BOOST_AUTO_TEST_CASE(a_build_that_throws_on_a_wallet_that_locked_is_reported)
{
    SendCase fx;
    fx.UnlockFor(UnlockScope::StakingOnly);
    BOOST_REQUIRE(fx.Begin());

    // One pool entry with no record behind it, and a target of one, so that no
    // top-up comes first.
    grc_test::ForcedArgGuard pool_size("keypool", "0");
    {
        LOCK(fx.wallet.cs_wallet);
        fx.wallet.setKeyPool.clear();
        fx.wallet.setKeyPool.insert(1000000);
    }

    // The builder's line after coin selection is written under this category.
    const LogCategoryForThisCase estimate_fee(BCLog::LogFlags::ESTIMATEFEE);

    const NothingCommitted before(fx);
    CapturedLogLines thrown("ReserveKeyFromKeyPool() : read failed");
    LockAtLogLine locker(fx.wallet, "Just after SelectCoins");
    const SendCoinsStatus status = fx.Send();
    BOOST_REQUIRE(locker.Fired());
    // The exception reached the send path, which logs it.
    BOOST_REQUIRE_EQUAL(thrown.m_lines.size(), 1u);
    BOOST_CHECK(status == SendCoinsStatus::WalletUnlockedForStakingOnly);
    BOOST_CHECK(fx.wallet.IsLocked());
    before.Check();
}

//! The same exception with the authorisation still there. A passphrase would not
//! help, so the status must not ask for one.
BOOST_AUTO_TEST_CASE(a_build_that_throws_on_an_authorised_wallet_is_a_creation_failure)
{
    SendCase fx;
    fx.UnlockFor(UnlockScope::StakingOnly);
    BOOST_REQUIRE(fx.Begin());

    // One pool entry with no record behind it, and no top-up, as above.
    grc_test::ForcedArgGuard pool_size("keypool", "0");
    {
        LOCK(fx.wallet.cs_wallet);
        fx.wallet.setKeyPool.clear();
        fx.wallet.setKeyPool.insert(1000000);
    }

    const NothingCommitted before(fx);
    CapturedLogLines thrown("ReserveKeyFromKeyPool() : read failed");
    const SendCoinsStatus status = fx.Send();
    // The build threw. One that only fails logs no such line.
    BOOST_REQUIRE_EQUAL(thrown.m_lines.size(), 1u);
    BOOST_CHECK_EQUAL(static_cast<int>(status), static_cast<int>(SendCoinsStatus::TransactionCreationFailed));
    before.Check();

    // Nothing ended the authorisation.
    BOOST_CHECK(fx.wallet.IsUnlockedForStakingOnly());
    const std::optional<CapabilityId> id = fx.wallet.IpcCapability({});
    BOOST_REQUIRE(id.has_value());
    BOOST_CHECK(CapabilityScope(fx.wallet, id, CapabilityKind::Send).Active());
}

//! Locked while the capability is still live: the capability alone would let
//! the build start, and it fails at the first signature.
BOOST_AUTO_TEST_CASE(a_wallet_locked_under_a_live_capability_is_reported)
{
    SendCase fx;
    fx.UnlockFor(UnlockScope::StakingOnly);
    BOOST_REQUIRE(fx.Begin());
    BOOST_REQUIRE(fx.wallet.Lock());

    const std::optional<CapabilityId> id = fx.wallet.IpcCapability({});
    BOOST_REQUIRE(id.has_value());
    BOOST_REQUIRE(CapabilityScope(fx.wallet, id, CapabilityKind::Send).Active());

    const NothingCommitted before(fx);
    BOOST_CHECK(fx.Send() == SendCoinsStatus::WalletUnlockedForStakingOnly);
    before.Check();
}

BOOST_AUTO_TEST_SUITE_END()
