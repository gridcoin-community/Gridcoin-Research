// Copyright (c) 2022 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <boost/test/unit_test.hpp>

#include <amount.h>
#include <chain.h>
#include <chainparams.h>
#include <gridcoin/account.h>
#include <gridcoin/beacon.h>
#include <gridcoin/claim.h>
#include <gridcoin/cpid.h>
#include <gridcoin/mrc.h>
#include <gridcoin/tally.h>
#include <interfaces/gui_state.h>
#include <interfaces/mrc.h>
#include <key.h>
#include <logging.h>
#include <miner.h>
#include <node/gui_cache.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <random.h>
#include <rpc/blockchain.h>
#include <support/allocators/secure.h>
#include <test/state_guard.h>
#include <txmempool.h>
#include <test/test_gridcoin.h>
#include <util.h>
#include <wallet/wallet.h>

#include <memory>

#include <functional>
#include <list>
#include <string>
#include <vector>

namespace {
//! Collects the log lines containing "ERROR" while alive.
class CapturedErrors
{
public:
    std::vector<std::string> m_lines;

    CapturedErrors()
        : m_callback(LogInstance().PushBackCallback([this](const std::string& line) {
              if (line.find("ERROR") != std::string::npos) m_lines.push_back(line);
          }))
    {
    }

    ~CapturedErrors() { LogInstance().DeleteCallback(m_callback); }
    CapturedErrors(const CapturedErrors&) = delete;
    CapturedErrors& operator=(const CapturedErrors&) = delete;

private:
    std::list<std::function<void(const std::string&)>>::iterator m_callback;
};

//! Wrap an MRC contract as a block carries it, as JudgeBlockPayingMRCs builds.
CTransaction MakeMrcContractTx(const GRC::MRC& mrc)
{
    CMutableTransaction mtx;
    mtx.vContracts.emplace_back(GRC::MakeContract<GRC::MRC>(3, GRC::ContractAction::ADD, mrc));
    return CTransaction(mtx);
}

struct Setup {
    // First member: restores the tip globals, mock time and the arguments
    // this fixture forces, after the members below are gone. The destructor
    // used to leave pindexGenesisBlock pointing at the index it had just
    // freed and to write empty strings where the arguments were absent.
    grc_test::StateGuard guard;

    CBlockIndex* pindex{nullptr};
    GRC::Cpid cpid = GRC::Cpid(InsecureRandBytes(16));
    GRC::ResearchAccount& account = GRC::Tally::CreateAccount(cpid);
    CWallet* wallet = new CWallet();
    GRC::Beacon beacon;
    CKey key;

    Setup() {
        GRC::GetBeaconRegistry().Reset();
        SelectParams(CBaseChainParams::MAIN);

        // Setup a mock chain.
        uint256* phash = new uint256(InsecureRandBytes(32));
        pindex = GRC::MockBlockIndex::InsertBlockIndex(*phash);
        pindexGenesisBlock = pindex;
        pindex->nVersion = 12;
        pindex->phashBlock = phash;
        // Needed because this code does not mock superblocks and inclusion of m_accrual
        // into the calculated accrual is dependent on a block's height being
        // lower than the last superblock's.
        // TODO(div72): Improve mockability of Tally.
        pindex->nHeight = -1;
        mapBlockIndex[pindex->GetBlockHash()] = pindex;
        for (int i = 1; i < Params().GetConsensus().MRCZeroPaymentInterval / (24 * 60 * 60) + 2; ++i) {
            phash = new uint256(InsecureRandBytes(32));
            CBlockIndex* pindexNext = GRC::MockBlockIndex::InsertBlockIndex(*phash);
            pindexNext->nHeight = i;
            pindexNext->nTime = pindex->nTime + 24 * 60 * 60;
            pindexNext->nVersion = 12;
            pindex->pnext = pindexNext;
            pindexNext->pprev = pindex;
            pindexNext->phashBlock = phash;
            pindex = pindexNext;
        }

        // These tests were written with these assumptions. If this statement
        // does not hold true in the future, please update.
        assert(pindex->nHeight >= 7);
        assert(pindex->nHeight < 179);

        CMutableTransaction tx;
        tx.nTime = pindexGenesisBlock->nTime;
        CTransaction ctx_tx(tx);

        key.MakeNewKey(false);

        // Scoped to the key insertion alone. Everything below reaches cs_main
        // -- the beacon registry calls, and Researcher::Reload by way of
        // StoreResearcher -- so holding cs_wallet across them registers
        // wallet->cs_wallet -> cs_main, inverting the canonical
        // cs_main -> cs_wallet order that the test bodies below take with
        // LOCK2. Nothing after this needs the wallet lock.
        {
            LOCK(wallet->cs_wallet);
            BOOST_REQUIRE(wallet->AddKey(key));
        }

        GRC::Contract contract = GRC::MakeContract<GRC::BeaconPayload>(
                GRC::ContractAction::ADD,
                cpid,
                key.GetPubKey()
        );

        account.m_first_block_ptr = pindexGenesisBlock;
        account.m_last_block_ptr = pindexGenesisBlock;

        GRC::GetBeaconRegistry().Add({contract, ctx_tx, pindexGenesisBlock});
        GRC::GetBeaconRegistry().ActivatePending({key.GetPubKey().GetID()}, tx.nTime, uint256(), 0);
        beacon = *GRC::GetBeaconRegistry().TryActive(cpid, pindex->nTime);

        SetMockTime(1);

        gArgs.ForceSetArg("forcecpid", cpid.ToString());
        GRC::Researcher::Reload({}, {});
    }

    //! Encrypt the wallet and unlock it for staking only, as a researcher who
    //! stakes runs it.
    void EncryptAndUnlockForStakingOnly()
    {
        const SecureString passphrase("mrc-tests");

        BOOST_REQUIRE(wallet->EncryptWallet(passphrase));
        wallet->Lock();
        BOOST_REQUIRE(wallet->Unlock(passphrase, UnlockScope::StakingOnly));
        BOOST_REQUIRE(wallet->IsUnlockedForStakingOnly());

        // The general route to the beacon key is refused from here on, so a
        // signature a case gets can only have come through a staking path.
        CKey general;
        BOOST_REQUIRE(!wallet->GetKey(key.GetPubKey().GetID(), general));
    }

    //! An MRC for \p mrc_cpid on the tip, signed with the fixture's beacon key.
    GRC::MRC SignedMRC(const GRC::Cpid& mrc_cpid, const CAmount research_subsidy, const CAmount fee)
    {
        GRC::MRC mrc;
        mrc.m_mining_id = mrc_cpid;
        mrc.m_client_version = "6.0.0.0";
        mrc.m_last_block_hash = pindex->GetBlockHash();
        mrc.m_research_subsidy = research_subsidy;
        mrc.m_fee = fee;

        BOOST_REQUIRE(mrc.Sign(key));

        return mrc;
    }

    //! An output of \p value to the address of the fixture's beacon, as an MRC is paid.
    CTxOut BeaconOutput(const CAmount value) const
    {
        CScript script;
        script.SetDestination(beacon.GetAddress());

        return CTxOut(value, script);
    }

    //! An output of \p value to the foundation, as its share of the MRC fees is paid.
    static CTxOut FoundationOutput(const CAmount value)
    {
        CScript script;
        script.SetDestination(FoundationSideStakeAddress());

        return CTxOut(value, script);
    }

    //!
    //! \brief Give another CPID an active beacon that carries the fixture's key, and the fixture's accrual of 72.
    //! The case removes the CPID's account when it is done (GRC::Tally::RemoveAccount).
    //!
    GRC::Cpid AddCpidWithFixtureKey() EXCLUSIVE_LOCKS_REQUIRED(cs_main)
    {
        const GRC::Cpid other_cpid(InsecureRandBytes(16));
        BOOST_REQUIRE(other_cpid != cpid);

        GRC::ResearchAccount& other_account = GRC::Tally::CreateAccount(other_cpid);
        other_account.m_first_block_ptr = pindexGenesisBlock;
        other_account.m_last_block_ptr = pindexGenesisBlock;
        other_account.m_accrual = 72;

        const GRC::Contract contract = GRC::MakeContract<GRC::BeaconPayload>(
            GRC::ContractAction::ADD,
            other_cpid,
            key.GetPubKey());

        // The registry keeps a beacon under its transaction's hash, so this transaction carries its contract: the
        // fixture's own advertisement is an empty transaction of the same time.
        CMutableTransaction beacon_tx;
        beacon_tx.nTime = pindexGenesisBlock->nTime;
        beacon_tx.vContracts.push_back(contract);

        GRC::GetBeaconRegistry().Add({contract, CTransaction(beacon_tx), pindexGenesisBlock});
        GRC::GetBeaconRegistry().ActivatePending({key.GetPubKey().GetID()}, beacon_tx.nTime, uint256(), 0);

        const GRC::BeaconOption other_beacon = GRC::GetBeaconRegistry().TryActive(other_cpid, pindex->nTime);
        BOOST_REQUIRE(other_beacon);
        BOOST_REQUIRE(other_beacon->GetAddress() == beacon.GetAddress());
        BOOST_REQUIRE(GRC::GetBeaconRegistry().TryActive(cpid, pindex->nTime));

        return other_cpid;
    }

    ~Setup() {
        GRC::GetBeaconRegistry().Reset();
        gArgs.ForceSetArg("forcecpid", "");
        gArgs.ForceSetArg("email", "noncruncher");
        GRC::Researcher::Reload();
        gArgs.ForceSetArg("email", "");
        GRC::Tally::RemoveAccount(cpid);

        // Mock time and the tip pointers are restored by `guard` once this
        // destructor has freed the mock chain.
        for (CBlockIndex* tip = pindex; tip->pprev; tip = tip->pprev) {
            mapBlockIndex.erase(tip->GetBlockHash());
            delete tip->phashBlock;
        }

        mapBlockIndex.erase(pindexGenesisBlock->GetBlockHash());
        delete pindexGenesisBlock->phashBlock;
        delete wallet;
    }
};
} // Anonymous namespace

BOOST_FIXTURE_TEST_SUITE(mrc_tests, Setup)

BOOST_AUTO_TEST_CASE(it_properly_records_blocks)
{
    pindex->AddMRCResearcherContext(cpid, 72, 0.0);
    pindex->pprev->pprev->SetResearcherContext(cpid, 72, 0.0);
    pindex->pprev->pprev->pprev->pprev->AddMRCResearcherContext(cpid, 72, 0.0);
    pindex->pprev->pprev->pprev->pprev->pprev->pprev->SetResearcherContext(cpid, 72, 0.0);

    {
        // Test runs single-threaded; pindexGenesisBlock is a Setup-fixture-
        // owned pointer, not the production global. Suppress the analyzer
        // warning rather than introducing a cs_main lock the test doesn't need.
        #if defined(__clang__)
        #pragma clang diagnostic push
        #pragma clang diagnostic ignored "-Wthread-safety-analysis"
        #endif
        CBlockIndex* index{pindexGenesisBlock};
        while (index) {
            GRC::Tally::RecordRewardBlock(index);
            index = index->pnext;
        }
        #if defined(__clang__)
        #pragma clang diagnostic pop
        #endif
    }

    BOOST_CHECK(account.m_last_block_ptr == pindex->pprev);
    GRC::Tally::ForgetRewardBlock(pindex);
    BOOST_CHECK(account.m_last_block_ptr == pindex->pprev->pprev);
    GRC::Tally::ForgetRewardBlock(pindex->pprev->pprev);
    BOOST_CHECK(account.m_last_block_ptr == pindex->pprev->pprev->pprev->pprev->pprev);
    GRC::Tally::ForgetRewardBlock(pindex->pprev->pprev->pprev->pprev);
    BOOST_CHECK(account.m_last_block_ptr == pindex->pprev->pprev->pprev->pprev->pprev->pprev);
    GRC::Tally::ForgetRewardBlock(pindex->pprev->pprev->pprev->pprev->pprev->pprev);

    BOOST_CHECK(account.m_last_block_ptr == nullptr);
    account.m_last_block_ptr = account.m_first_block_ptr;
}

BOOST_AUTO_TEST_CASE(it_has_proper_fees_for_newbies)
{
    GRC::MRC mrc;
    mrc.m_mining_id = cpid;
    mrc.m_research_subsidy = 72;

    LOCK(cs_main);

    // Before:
    mrc.m_last_block_hash = pindex->pprev->pprev->GetBlockHash();
    BOOST_CHECK_EQUAL(mrc.ComputeMRCFee(), mrc.m_research_subsidy);

    // At the border:
    mrc.m_last_block_hash = pindex->pprev->GetBlockHash();
    BOOST_CHECK_EQUAL(mrc.ComputeMRCFee(), 28);

    // After:
    mrc.m_last_block_hash = pindex->GetBlockHash();
    BOOST_CHECK_EQUAL(mrc.ComputeMRCFee(), 26);
}

BOOST_AUTO_TEST_CASE(it_rejects_invalid_claims)
{
    GRC::MRC mrc;

    LOCK(cs_main);

    mrc.m_mining_id = cpid;
    mrc.m_client_version = "6.0.0.0";
    mrc.m_last_block_hash = pindex->GetBlockHash();

    BOOST_CHECK(!mrc.WellFormed());

    mrc.m_research_subsidy = 72;
    account.m_accrual = 72;

    mrc.Sign(key);
    BOOST_CHECK(mrc.WellFormed());

    BOOST_CHECK(!ValidateMRC(pindex, mrc));

    mrc.m_fee = mrc.ComputeMRCFee();

    // The hash now includes the fee.
    mrc.Sign(key);
    BOOST_CHECK(ValidateMRC(pindex, mrc));

    mrc.m_research_subsidy = 9223372036854775807; // Get rich.
    BOOST_CHECK(!ValidateMRC(pindex, mrc));
    mrc.m_research_subsidy = 72;

    mrc.m_last_block_hash = pindex->pprev->GetBlockHash(); // Older request.
    mrc.Sign(key);
    BOOST_CHECK(!ValidateMRC(pindex, mrc));
    mrc.m_last_block_hash = pindex->GetBlockHash();
    mrc.Sign(key);

    mrc.m_fee = 0; // Tax evasion.
    BOOST_CHECK(!ValidateMRC(pindex, mrc));
}

BOOST_AUTO_TEST_CASE(createmrc_creates_valid_mrcs)
{
    account.m_accrual = 72;
    GRC::MRC mrc;
    CAmount reward{0}, fee{0};

    LOCK2(cs_main, wallet->cs_wallet);

    GRC::CreateMRC(pindex->pprev, mrc, reward, fee, wallet);

    BOOST_CHECK_EQUAL(reward, 72);
    BOOST_CHECK_EQUAL(fee, 28);

    BOOST_CHECK(mrc.WellFormed());
    BOOST_CHECK(ValidateMRC(pindex->pprev, mrc));
}

BOOST_AUTO_TEST_CASE(it_accepts_valid_fees)
{
    account.m_accrual = 72;
    GRC::MRC mrc;
    CAmount reward{0}, fee{0};

    LOCK2(cs_main, wallet->cs_wallet);

    GRC::CreateMRC(pindex->pprev, mrc, reward, fee, wallet);

    mrc.m_fee = 14;
    mrc.Sign(key);
    BOOST_CHECK(!ValidateMRC(pindex->pprev, mrc));
    mrc.m_fee = 28;
    mrc.Sign(key);
    BOOST_CHECK(ValidateMRC(pindex->pprev, mrc));
    mrc.m_fee = 56;
    mrc.Sign(key);
    BOOST_CHECK(ValidateMRC(pindex->pprev, mrc));
    mrc.m_fee = 73;
    mrc.Sign(key);
    BOOST_CHECK(!ValidateMRC(pindex->pprev, mrc));
}

BOOST_AUTO_TEST_CASE(it_creates_valid_mrc_claims)
{
    CBlock block;
    block.vtx.resize(2);
    CMutableTransaction mtxCoinstake;
    mtxCoinstake.vin.resize(1);
    mtxCoinstake.vout.resize(2);
    CMutableTransaction mtxCoinbase;
    std::map<GRC::Cpid, std::pair<uint256, GRC::MRC>> mrc_map;
    std::map<GRC::Cpid, uint256> mrc_tx_map;

    account.m_accrual = 72;

    LOCK2(cs_main, wallet->cs_wallet);

    pindex->pprev->AddMRCResearcherContext(cpid, 72, 0.0);

    BOOST_CHECK(CreateRestOfTheBlock(block, mtxCoinbase, mtxCoinstake, pindex->pprev, mrc_map));

    GRC::MRC mrc;
    CAmount reward{0}, fee{0};
    GRC::CreateMRC(pindex->pprev, mrc, reward, fee, wallet);
    mrc_map[cpid] = {uint256{}, mrc};

    GRC::Claim claim;

    uint32_t claim_contract_version = 2;

    BOOST_CHECK(CreateGridcoinReward(mtxCoinbase, mtxCoinstake, block, pindex->pprev, reward, claim));

    BOOST_CHECK(CreateMRCRewards(mtxCoinbase, mtxCoinstake, block, mrc_map, mrc_tx_map, reward, claim_contract_version, claim, wallet));

    // TODO(div72): Separate this test into pieces and actually have it do
    // some useful testing by testing the validation logic against it.
    // Currently the miner code is too coupled together which makes this
    // infeasible without having a mess of spaghetti code for working
    // around this.
}

// The node's GUI state cache quotes the MRC request page's figures on every tip
// once synced, with a trial claim. For a researcher just paid, with nothing
// accrued, the trial's "no positive research reward pending" is routine, and must
// not write a default-level ERROR line per tip. The RPC and submit paths still do.
BOOST_AUTO_TEST_CASE(the_gui_cache_trial_with_nothing_accrued_logs_no_error)
{
    // Regtest opens the MRC version gate from genesis, so the quote reaches its
    // trial claim on this mock chain. The fixture's StateGuard puts the network,
    // the tip and the clock back.
    SelectParams(CBaseChainParams::REGTEST);
    account.m_accrual = 0;
    g_previous_block_time = GetAdjustedTime();

    LOCK(cs_main);
    pindexBest = pindex;
    nBestHeight = pindex->nHeight;

    // A synced, eligible researcher: what the cache's researcher part reports
    // for this fixture's active beacon.
    interfaces::GuiStateSnapshot snap;
    snap.out_of_sync = false;
    snap.has_researcher = true;
    snap.researcher.has_active_beacon = true;

    CapturedErrors errors;

    node::MakeProductionCompute().mrc(snap);

    BOOST_REQUIRE(snap.has_mrc);
    BOOST_CHECK(!snap.mrc.out_of_sync);
    BOOST_CHECK(snap.mrc.block_version_valid);
    BOOST_CHECK(snap.mrc.create_error);
    BOOST_CHECK(snap.mrc.create_error_msg.find("No positive research reward pending") != std::string::npos);
    BOOST_CHECK(errors.m_lines.empty());

    // The same claim through the RPC's and the submit's call still logs it.
    GRC::MRC mrc;
    CAmount reward{0}, fee{0};
    BOOST_CHECK_THROW(GRC::CreateMRC(pindex, mrc, reward, fee, wallet), GRC::MRC_error);
    BOOST_REQUIRE_EQUAL(errors.m_lines.size(), 1U);
    BOOST_CHECK(errors.m_lines[0].find("No positive research reward pending") != std::string::npos);
}

// A GUI's fee-boost quote (GuiState::requestMRCQuote) is the cache's trial claim
// at the boost asked: the same shared MRC snapshot code with that boost, with the
// researcher's eligibility read from the cache's snapshot, and as quiet.
BOOST_AUTO_TEST_CASE(the_gui_cache_quote_is_the_trial_at_the_boost_asked)
{
    // Regtest opens the MRC version gate on this mock chain (see above). The
    // fixture's StateGuard puts the network, the tip and the clock back.
    SelectParams(CBaseChainParams::REGTEST);
    account.m_accrual = 72;
    g_previous_block_time = GetAdjustedTime();

    LOCK(cs_main);
    // The block createmrc_creates_valid_mrcs claims at.
    pindexBest = pindex->pprev;
    nBestHeight = pindexBest->nHeight;

    // A synced, eligible researcher in the cache's snapshot.
    interfaces::GuiStateSnapshot current;
    current.out_of_sync = false;
    current.has_researcher = true;
    current.researcher.has_active_beacon = true;

    const node::GuiCache::Compute compute = node::MakeProductionCompute();
    CapturedErrors errors;

    // Unboosted, the trial gives the reward and the minimum fee.
    const interfaces::MRCSnapshot unboosted = compute.mrc_quote(0, current);
    BOOST_CHECK(!unboosted.out_of_sync);
    BOOST_CHECK(unboosted.block_version_valid);
    BOOST_REQUIRE_MESSAGE(!unboosted.create_error, unboosted.create_error_msg);
    BOOST_REQUIRE_GT(unboosted.reward, unboosted.min_fee);

    // Boosted, the quote asks for the minimum fee plus the boost, and reruns the
    // trial at that fee.
    const CAmount boost = unboosted.reward - unboosted.min_fee;
    interfaces::MRCSnapshot quote = compute.mrc_quote(boost, current);
    BOOST_CHECK(!quote.create_error);
    BOOST_CHECK(!quote.boosted_fee_error);
    BOOST_CHECK_EQUAL(quote.reward, unboosted.reward);
    BOOST_CHECK_EQUAL(quote.min_fee, unboosted.min_fee);
    BOOST_CHECK_EQUAL(quote.fee, unboosted.reward);

    // One unit more and the boosted rerun refuses the fee, in the quote alone.
    quote = compute.mrc_quote(boost + 1, current);
    BOOST_CHECK(quote.boosted_fee_error);
    BOOST_CHECK(quote.boosted_fee_error_msg.find("greater than the computed research reward") != std::string::npos);
    BOOST_CHECK_EQUAL(quote.fee, unboosted.reward + 1);
    BOOST_CHECK(errors.m_lines.empty());

    // Not an eligible researcher in the cache's snapshot: no trial at all.
    current.researcher.has_active_beacon = false;
    quote = compute.mrc_quote(boost, current);
    BOOST_CHECK(!quote.create_error);
    BOOST_CHECK_EQUAL(quote.reward, 0);
    BOOST_CHECK_EQUAL(quote.fee, 0);
}

// DESIGN rule: a submit whose rebuilt fee is higher, or whose net payout is lower,
// than the terms the user confirmed is refused with the fresh figures and
// broadcasts nothing. This runs the real MRCImpl::Submit on the mock chain of the
// quote case above, with the fixture wallet signing the rebuilt claim.
BOOST_AUTO_TEST_CASE(submit_refuses_a_higher_fee_than_confirmed_and_broadcasts_nothing)
{
    SelectParams(CBaseChainParams::REGTEST);
    account.m_accrual = 72;
    g_previous_block_time = GetAdjustedTime();

    LOCK(cs_main);
    pindexBest = pindex->pprev;
    nBestHeight = pindexBest->nHeight;

    interfaces::GuiStateSnapshot current;
    current.out_of_sync = false;
    current.has_researcher = true;
    current.researcher.has_active_beacon = true;

    const node::GuiCache::Compute compute = node::MakeProductionCompute();
    // The fee the user confirms is the quoted one: the minimum plus a boost of one
    // unit (the mock chain's minimum fee is zero).
    constexpr CAmount boost = 1;
    const interfaces::MRCSnapshot quote = compute.mrc_quote(boost, current);
    BOOST_REQUIRE_MESSAGE(!quote.create_error, quote.create_error_msg);
    BOOST_REQUIRE(!quote.boosted_fee_error);
    BOOST_REQUIRE_GT(quote.reward, quote.fee);
    BOOST_REQUIRE_EQUAL(quote.fee, quote.min_fee + boost);

    const size_t wallet_txs = WITH_LOCK(wallet->cs_wallet, return wallet->mapWallet.size());
    const unsigned long pool_txs = mempool.size();

    const std::unique_ptr<interfaces::MRC> mrc = interfaces::MakeMRC(wallet);

    // Fee: the user confirmed one unit below what the rebuilt claim pays.
    interfaces::MRCSubmitResult res = mrc->submitConfirmed(boost, /*wallet_locked=*/false,
                                                           quote.fee - 1, quote.reward - quote.fee);
    BOOST_CHECK(res.terms_changed);
    BOOST_CHECK(!res.success);
    BOOST_CHECK(!res.error.empty());
    BOOST_CHECK_EQUAL(res.fresh_fee, quote.fee);
    BOOST_CHECK_EQUAL(res.fresh_reward, quote.reward);
    BOOST_CHECK_EQUAL(WITH_LOCK(wallet->cs_wallet, return wallet->mapWallet.size()), wallet_txs);
    BOOST_CHECK_EQUAL(mempool.size(), pool_txs);

    // Net payout: the fee holds, the user confirmed one unit more than it nets.
    res = mrc->submitConfirmed(boost, /*wallet_locked=*/false, quote.fee, quote.reward - quote.fee + 1);
    BOOST_CHECK(res.terms_changed);
    BOOST_CHECK(!res.success);
    BOOST_CHECK_EQUAL(res.fresh_fee, quote.fee);
    BOOST_CHECK_EQUAL(res.fresh_reward, quote.reward);
    BOOST_CHECK_EQUAL(WITH_LOCK(wallet->cs_wallet, return wallet->mapWallet.size()), wallet_txs);
    BOOST_CHECK_EQUAL(mempool.size(), pool_txs);
}

// DESIGN rule: a user action re-checks the state in the core. The GUI's eligibility
// comes from a pushed snapshot that can be seconds old, so the core refuses a
// submit while the tip has fallen behind, with nothing built or sent. The fixture's
// StateGuard puts the clock back.
BOOST_AUTO_TEST_CASE(submit_refuses_while_out_of_sync_and_broadcasts_nothing)
{
    SelectParams(CBaseChainParams::REGTEST);
    account.m_accrual = 72;
    g_previous_block_time = GetAdjustedTime();

    LOCK(cs_main);
    pindexBest = pindex->pprev;
    nBestHeight = pindexBest->nHeight;

    interfaces::GuiStateSnapshot current;
    current.out_of_sync = false;
    current.has_researcher = true;
    current.researcher.has_active_beacon = true;

    const node::GuiCache::Compute compute = node::MakeProductionCompute();
    constexpr CAmount boost = 1;
    const interfaces::MRCSnapshot quote = compute.mrc_quote(boost, current);
    BOOST_REQUIRE_MESSAGE(!quote.create_error, quote.create_error_msg);
    BOOST_REQUIRE(!quote.boosted_fee_error);
    BOOST_REQUIRE_GT(quote.reward, quote.fee);

    const size_t wallet_txs = WITH_LOCK(wallet->cs_wallet, return wallet->mapWallet.size());
    const unsigned long pool_txs = mempool.size();

    const std::unique_ptr<interfaces::MRC> mrc = interfaces::MakeMRC(wallet);

    // The tip is now 900 s old (the limit), so the node is out of sync.
    SetMockTime(GetTime() + 900);
    BOOST_REQUIRE(OutOfSyncByAge());

    const interfaces::MRCSubmitResult res = mrc->submitConfirmed(boost, /*wallet_locked=*/false,
                                                                 quote.fee, quote.reward - quote.fee);
    BOOST_CHECK(!res.success);
    BOOST_CHECK(!res.terms_changed);
    BOOST_CHECK_EQUAL(res.error, "The wallet is out of sync; the claim was not sent.");
    BOOST_CHECK_EQUAL(WITH_LOCK(wallet->cs_wallet, return wallet->mapWallet.size()), wallet_txs);
    BOOST_CHECK_EQUAL(mempool.size(), pool_txs);
}

BOOST_AUTO_TEST_CASE(terms_hold_only_when_paying_no_more_and_receiving_no_less)
{
    // The user confirmed paying at most 10 and receiving at least 90.
    BOOST_CHECK(GRC::MRCTermsHold(10, 100, 10, 90));
    BOOST_CHECK(!GRC::MRCTermsHold(11, 100, 10, 90)); // fee higher
    BOOST_CHECK(!GRC::MRCTermsHold(10, 99, 10, 90));  // net 89 < 90
    BOOST_CHECK(GRC::MRCTermsHold(9, 100, 10, 90));   // pays less, nets more
    BOOST_CHECK(!GRC::MRCTermsHold(10, 100, 10, 91)); // net 90 < 91
}

//! A researcher staking from a wallet unlocked for staking only signs the claim
//! in each block it stakes with its beacon key.
BOOST_AUTO_TEST_CASE(claim_signed_under_staking_only)
{
    EncryptAndUnlockForStakingOnly();

    CMutableTransaction coinstake;
    coinstake.nTime = pindex->nTime;
    coinstake.vin.resize(1);
    coinstake.vin[0].prevout = COutPoint(GetRandHash(), 0);
    coinstake.vout.resize(2);
    coinstake.vout[0].SetEmpty();

    CBlock block;
    block.nTime = pindex->nTime;
    block.hashPrevBlock = pindex->pprev->GetBlockHash();
    block.vtx.resize(2);
    block.vtx[1] = CTransaction(coinstake);

    GRC::Claim claim;
    claim.m_mining_id = cpid;

    LOCK(cs_main);

    // The dry run that CreateMRCRewards makes before it commits to a research
    // claim checks only that the key can be had.
    BOOST_CHECK(TrySignClaim(wallet, claim, block, /*dry_run=*/true));
    BOOST_CHECK(claim.m_signature.empty());

    BOOST_REQUIRE(TrySignClaim(wallet, claim, block, /*dry_run=*/false));
    BOOST_CHECK(claim.VerifySignature(key.GetPubKey(), block.hashPrevBlock, block.vtx[1]));
}

//! The MRC request page's preview, on a researcher wallet unlocked for staking
//! only, shows the fee and no error. Its trial claim is built unsigned: the
//! preview needs the fee, not a signature, and the general route to the beacon
//! key is refused under staking only.
BOOST_AUTO_TEST_CASE(mrc_snapshot_no_error_under_staking_only)
{
    // Large enough that the fee, a small fraction of it under regtest's short
    // zero-payout interval, is not rounded away.
    const CAmount accrual = 1000 * COIN;
    account.m_accrual = accrual;
    EncryptAndUnlockForStakingOnly();

    // The snapshot reaches CreateMRC only from the V12 height, which regtest
    // puts at genesis and mainnet far above this mock chain. The fixture's
    // guard puts the network back.
    SelectParams(CBaseChainParams::REGTEST);

    {
        LOCK(cs_main);
        pindexBest = pindex;
    }

    // In sync.
    g_previous_block_time.store(GetAdjustedTime());

    const std::unique_ptr<interfaces::MRC> mrc_interface = interfaces::MakeMRC(wallet);
    const interfaces::MRCSnapshot snap = mrc_interface->snapshot(/*fee_boost=*/0,
                                                                 /*wallet_locked=*/false,
                                                                 /*researcher_eligible=*/true);

    BOOST_REQUIRE(!snap.out_of_sync);
    BOOST_REQUIRE(snap.block_version_valid);
    BOOST_CHECK_MESSAGE(!snap.create_error, snap.create_error_msg);
    BOOST_CHECK_EQUAL(snap.reward, accrual);
    BOOST_CHECK(snap.min_fee > 0);
    BOOST_CHECK(snap.min_fee < snap.reward);
}

// A block pays two claims whose transaction order differs from their CPID
// order: each payout output resolves to its own claim. Pairing an output
// with a position in either order would map one of the two outputs to the
// other claim (the removed mapping paired the first tail output with the
// contract whose transaction the block walk met first); the payout-script
// match cannot.
BOOST_AUTO_TEST_CASE(each_payout_output_resolves_to_its_own_claim_across_orderings)
{
    LOCK(cs_main);

    // A second researcher on its own beacon key, so its claim pays at an
    // address of its own.
    CKey other_key;
    other_key.MakeNewKey(false);

    const GRC::Cpid other_cpid(InsecureRandBytes(16));
    BOOST_REQUIRE(other_cpid != cpid);

    const GRC::Contract other_beacon_contract = GRC::MakeContract<GRC::BeaconPayload>(
        GRC::ContractAction::ADD, other_cpid, other_key.GetPubKey());

    CMutableTransaction other_beacon_tx;
    other_beacon_tx.nTime = pindexGenesisBlock->nTime;
    other_beacon_tx.vContracts.push_back(other_beacon_contract);

    GRC::GetBeaconRegistry().Add(
        {other_beacon_contract, CTransaction(other_beacon_tx), pindexGenesisBlock});
    GRC::GetBeaconRegistry().ActivatePending(
        {other_key.GetPubKey().GetID()}, other_beacon_tx.nTime, uint256(), 0);

    const GRC::BeaconOption other_beacon =
        GRC::GetBeaconRegistry().TryActive(other_cpid, pindex->nTime);
    BOOST_REQUIRE(other_beacon);
    BOOST_REQUIRE(other_beacon->GetAddress() != beacon.GetAddress());
    BOOST_REQUIRE(GRC::GetBeaconRegistry().TryActive(cpid, pindex->nTime));

    // The miner emits the payouts in CPID order: first names the smaller
    // CPID, last the greater. The block's transactions carry the contracts
    // in the opposite order.
    const bool fixture_is_first = cpid < other_cpid;
    const GRC::Cpid& first_cpid = fixture_is_first ? cpid : other_cpid;
    const GRC::Cpid& last_cpid = fixture_is_first ? other_cpid : cpid;

    const auto signer_for = [&](const GRC::Cpid& target) -> CKey& {
        return target == cpid ? key : other_key;
    };

    const auto make_mrc = [&](const GRC::Cpid& target, CKey& signer,
                              CAmount subsidy, CAmount fee) {
        GRC::MRC mrc;
        mrc.m_mining_id = target;
        mrc.m_client_version = "6.0.0.0";
        mrc.m_last_block_hash = pindex->GetBlockHash();
        mrc.m_research_subsidy = subsidy;
        mrc.m_fee = fee;
        BOOST_REQUIRE(mrc.Sign(signer));
        return mrc;
    };

    const GRC::MRC first_mrc = make_mrc(first_cpid, signer_for(first_cpid), 1000, 100);
    const GRC::MRC last_mrc = make_mrc(last_cpid, signer_for(last_cpid), 2000, 200);

    CBlock block;
    block.vtx.push_back(CTransaction(CMutableTransaction())); // coinbase
    block.vtx.push_back(MakeMrcContractTx(last_mrc));  // transaction order:
    block.vtx.push_back(MakeMrcContractTx(first_mrc)); // the greater CPID met

    // Resolve the two payout scripts here. A helper lambda body is a
    // fresh function for clang's thread safety analysis: it does not
    // inherit this case's cs_main hold, so calling TryActive from one
    // warns even though the lock is demonstrably held.
    const GRC::BeaconOption first_beacon =
        GRC::GetBeaconRegistry().TryActive(first_cpid, pindex->nTime);
    BOOST_REQUIRE(first_beacon);

    const GRC::BeaconOption last_beacon =
        GRC::GetBeaconRegistry().TryActive(last_cpid, pindex->nTime);
    BOOST_REQUIRE(last_beacon);

    CScript first_script;
    first_script.SetDestination(first_beacon->GetAddress());

    CScript last_script;
    last_script.SetDestination(last_beacon->GetAddress());

    // The staking transaction: empty output, stake, foundation fee share,
    // then the payouts in the miner's CPID order - first's then last's.
    CMutableTransaction coinstake;
    coinstake.vout.push_back(CTxOut());

    CKey stake_key;
    stake_key.MakeNewKey(false);
    CScript stake_script;
    stake_script.SetDestination(stake_key.GetPubKey().GetID());
    coinstake.vout.emplace_back(100 * COIN, stake_script);
    coinstake.vout.push_back(FoundationOutput(240));

    const unsigned int first_vout = coinstake.vout.size();
    coinstake.vout.emplace_back(900, first_script);
    const unsigned int last_vout = coinstake.vout.size();
    coinstake.vout.emplace_back(1800, last_script);

    const CTransaction payout(coinstake);
    BOOST_REQUIRE(first_vout + 1 == last_vout);

    const size_t tail_begin = payout.vout.size() - 2;

    const std::optional<GRC::MRC> resolved_first =
        GRC::MRCClaimPaidByOutput(block, payout, first_vout, tail_begin);
    BOOST_REQUIRE(resolved_first);
    BOOST_REQUIRE(resolved_first->m_mining_id.TryCpid());
    BOOST_CHECK(*resolved_first->m_mining_id.TryCpid() == first_cpid);
    BOOST_CHECK_EQUAL(resolved_first->m_fee, CAmount(100));
    BOOST_CHECK_EQUAL(resolved_first->m_research_subsidy, CAmount(1000));

    const std::optional<GRC::MRC> resolved_last =
        GRC::MRCClaimPaidByOutput(block, payout, last_vout, tail_begin);
    BOOST_REQUIRE(resolved_last);
    BOOST_REQUIRE(resolved_last->m_mining_id.TryCpid());
    BOOST_CHECK(*resolved_last->m_mining_id.TryCpid() == last_cpid);
    BOOST_CHECK_EQUAL(resolved_last->m_fee, CAmount(200));
    BOOST_CHECK_EQUAL(resolved_last->m_research_subsidy, CAmount(2000));

    // An output inside the staking transaction but outside the payout tail
    // - the foundation's fee share here - is no claim payment at all.
    BOOST_CHECK(!GRC::MRCClaimPaidByOutput(block, payout, 2, tail_begin));
}

// The registry holds only each CPID's current beacon: once the
// researcher renews to a fresh key, the payout the old address received
// derives from nothing, and the resolution falls back to the miner's
// CPID emission order, read off the block itself.
BOOST_AUTO_TEST_CASE(a_payout_made_before_a_beacon_renewal_still_resolves_to_its_claim)
{
    LOCK(cs_main);

    // A researcher of its own, so the fixture's beacon stays untouched
    // by the renewal below.
    const GRC::Cpid claimant(InsecureRandBytes(16));
    BOOST_REQUIRE(claimant != cpid);

    CKey original_key;
    original_key.MakeNewKey(false);

    const GRC::Contract original = GRC::MakeContract<GRC::BeaconPayload>(
        GRC::ContractAction::ADD, claimant, original_key.GetPubKey());

    CMutableTransaction original_tx;
    original_tx.nTime = pindexGenesisBlock->nTime;
    original_tx.vContracts.push_back(original);

    GRC::GetBeaconRegistry().Add({original, CTransaction(original_tx), pindexGenesisBlock});
    GRC::GetBeaconRegistry().ActivatePending(
        {original_key.GetPubKey().GetID()}, original_tx.nTime, uint256(), 0);

    const GRC::BeaconOption paid_beacon =
        GRC::GetBeaconRegistry().TryActive(claimant, pindex->nTime);
    BOOST_REQUIRE(paid_beacon);

    GRC::MRC mrc;
    mrc.m_mining_id = claimant;
    mrc.m_client_version = "6.0.0.0";
    mrc.m_last_block_hash = pindex->GetBlockHash();
    mrc.m_research_subsidy = 1000;
    mrc.m_fee = 100;
    BOOST_REQUIRE(mrc.Sign(original_key));

    CBlock block;
    block.vtx.push_back(CTransaction(CMutableTransaction())); // coinbase
    block.vtx.push_back(MakeMrcContractTx(mrc));

    // The staking transaction that paid the claim at that beacon address.
    CScript paid_to;
    paid_to.SetDestination(paid_beacon->GetAddress());

    CMutableTransaction coinstake;
    coinstake.vout.push_back(CTxOut());

    CKey stake_key;
    stake_key.MakeNewKey(false);
    CScript stake_script;
    stake_script.SetDestination(stake_key.GetPubKey().GetID());
    coinstake.vout.emplace_back(100 * COIN, stake_script);
    coinstake.vout.push_back(FoundationOutput(240));

    const unsigned int paid_vout = coinstake.vout.size();
    coinstake.vout.emplace_back(900, paid_to);

    const CTransaction payout(coinstake);
    const size_t tail_begin = payout.vout.size() - 1;

    // While the beacon still carries the key the payout went to, the
    // payout-script match names the claim.
    const std::optional<GRC::MRC> resolved_before =
        GRC::MRCClaimPaidByOutput(block, payout, paid_vout, tail_begin);
    BOOST_REQUIRE(resolved_before);
    BOOST_REQUIRE(resolved_before->m_mining_id.TryCpid());
    BOOST_CHECK(*resolved_before->m_mining_id.TryCpid() == claimant);

    // The researcher renews to a fresh key. The registry keeps the
    // newest beacon only: TryActive hands it back even for the older
    // time, so the paid address no longer derives from anything.
    CKey renewed_key;
    renewed_key.MakeNewKey(false);

    const GRC::Contract renewal = GRC::MakeContract<GRC::BeaconPayload>(
        GRC::ContractAction::ADD, claimant, renewed_key.GetPubKey());

    CMutableTransaction renewal_tx;
    renewal_tx.nTime = pindex->nTime + 1;
    renewal_tx.vContracts.push_back(renewal);

    GRC::GetBeaconRegistry().Add({renewal, CTransaction(renewal_tx), pindex});
    GRC::GetBeaconRegistry().ActivatePending(
        {renewed_key.GetPubKey().GetID()}, renewal_tx.nTime, uint256(), 0);

    const GRC::BeaconOption renewed =
        GRC::GetBeaconRegistry().TryActive(claimant, pindex->nTime);
    BOOST_REQUIRE(renewed);
    BOOST_REQUIRE(renewed->GetAddress() != paid_beacon->GetAddress());

    // The payout output still stands, and the fallback resolves it:
    // the block carries the one contract, the tail the one payment,
    // and the miner's emission order pairs them.
    const std::optional<GRC::MRC> resolved_after =
        GRC::MRCClaimPaidByOutput(block, payout, paid_vout, tail_begin);
    BOOST_REQUIRE(resolved_after);
    BOOST_REQUIRE(resolved_after->m_mining_id.TryCpid());
    BOOST_CHECK(*resolved_after->m_mining_id.TryCpid() == claimant);
    BOOST_CHECK_EQUAL(resolved_after->m_fee, CAmount(100));
    BOOST_CHECK_EQUAL(resolved_after->m_research_subsidy, CAmount(1000));

    // The fallback pairs only when the block's contracts and the tail's
    // outputs stand one for one: a longer tail gets no guess.
    CMutableTransaction longer(coinstake);
    longer.vout.emplace_back(500, stake_script);

    const CTransaction longer_payout(longer);
    BOOST_CHECK(!GRC::MRCClaimPaidByOutput(
        block, longer_payout, paid_vout, longer_payout.vout.size() - 2));
}

// Two claims of one block paid at one address, which only history below
// block version 15 can hold (MRCPaidAtNewAddress): the k-th output on the
// address pairs with the k-th matching contract sorted by CPID. A
// documented deterministic tie-break for a stable history answer, not an
// ordering assumption about the block's transaction order or emission.
BOOST_AUTO_TEST_CASE(claims_at_one_payout_address_pair_with_the_cpid_order_tie_break)
{
    LOCK(cs_main);

    // The helper researcher carries the fixture's beacon key, so both claims
    // pay at the fixture's beacon address.
    const GRC::Cpid other_cpid = AddCpidWithFixtureKey();

    const bool fixture_is_first = cpid < other_cpid;
    const GRC::Cpid& first_cpid = fixture_is_first ? cpid : other_cpid;
    const GRC::Cpid& last_cpid = fixture_is_first ? other_cpid : cpid;

    const GRC::MRC first_mrc = SignedMRC(first_cpid, 1000, 100);
    const GRC::MRC last_mrc = SignedMRC(last_cpid, 2000, 200);

    CBlock block;
    block.vtx.push_back(CTransaction(CMutableTransaction())); // coinbase
    block.vtx.push_back(MakeMrcContractTx(last_mrc));  // transaction order
    block.vtx.push_back(MakeMrcContractTx(first_mrc)); // again inverted

    CMutableTransaction coinstake;
    coinstake.vout.push_back(CTxOut());

    CKey stake_key;
    stake_key.MakeNewKey(false);
    CScript stake_script;
    stake_script.SetDestination(stake_key.GetPubKey().GetID());
    coinstake.vout.emplace_back(100 * COIN, stake_script);

    // Both payouts carry the one beacon script: the first tail output is
    // assigned to the CPID-first contract, the second to the CPID-last one.
    const unsigned int first_vout = coinstake.vout.size();
    coinstake.vout.push_back(BeaconOutput(900));
    const unsigned int last_vout = coinstake.vout.size();
    coinstake.vout.push_back(BeaconOutput(1800));

    const CTransaction payout(coinstake);

    const size_t tail_begin = payout.vout.size() - 2;

    const std::optional<GRC::MRC> resolved_first =
        GRC::MRCClaimPaidByOutput(block, payout, first_vout, tail_begin);
    BOOST_REQUIRE(resolved_first);
    BOOST_REQUIRE(resolved_first->m_mining_id.TryCpid());
    BOOST_CHECK(*resolved_first->m_mining_id.TryCpid() == first_cpid);
    BOOST_CHECK_EQUAL(resolved_first->m_fee, CAmount(100));

    const std::optional<GRC::MRC> resolved_last =
        GRC::MRCClaimPaidByOutput(block, payout, last_vout, tail_begin);
    BOOST_REQUIRE(resolved_last);
    BOOST_REQUIRE(resolved_last->m_mining_id.TryCpid());
    BOOST_CHECK(*resolved_last->m_mining_id.TryCpid() == last_cpid);
    BOOST_CHECK_EQUAL(resolved_last->m_fee, CAmount(200));

    GRC::Tally::RemoveAccount(other_cpid);
}


BOOST_AUTO_TEST_SUITE_END()
