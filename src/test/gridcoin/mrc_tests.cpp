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
#include <gridcoin/consensus/block_rewards.h>
#include <gridcoin/contract/contract.h>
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
#include <tinyformat.h>
#include <util.h>
#include <validation.h>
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

// MakeTx, MakeMrcTx and MakeEntry as txmempool_tests has them: a mempool entry
// for an MRC at a given fee and CPID.

//! Build a v2 transaction carrying the supplied contracts (if any).
CTransaction MakeTx(const std::vector<GRC::Contract>& contracts = {},
                    const std::vector<CTxIn>& vin = {},
                    const std::vector<CTxOut>& vout = {})
{
    CMutableTransaction mtx;
    mtx.nVersion = 2;
    mtx.vin = vin;
    mtx.vout = vout;
    mtx.vContracts = contracts;
    return CTransaction(mtx);
}

//! Build a v2 transaction carrying a single MRC contract for the given CPID.
CTransaction MakeMrcTx(const GRC::Cpid& cpid, CAmount fee, const uint256& last_block = uint256())
{
    GRC::MRC mrc;
    mrc.m_mining_id = cpid;
    mrc.m_fee = fee;
    mrc.m_last_block_hash = last_block;
    return MakeTx({GRC::MakeContract<GRC::MRC>(GRC::ContractAction::ADD, mrc)});
}

CTxMemPoolEntry MakeEntry(const CTransaction& tx)
{
    return CTxMemPoolEntry(tx, 0, 0, 0, ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION));
}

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

    //! An MRC for the fixture's CPID on the tip, signed with its beacon key.
    GRC::MRC SignedMRC(const CAmount research_subsidy, const CAmount fee)
    {
        return SignedMRC(cpid, research_subsidy, fee);
    }

    //! An MRC for \p mrc_cpid on the tip, signed with the fixture's beacon key.
    GRC::MRC SignedMRC(const GRC::Cpid& mrc_cpid, const CAmount research_subsidy, const CAmount fee)
    {
        GRC::MRC mrc(GRC::MRC::VersionForBlock(pindex->nHeight + 1));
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
    //! \brief Judge, as block validation does, a block on the tip that pays \p mrc. Its coinstake returns the stake
    //! it spends and nothing more, and then carries \p mrc_outputs. Its claim is a non-cruncher's.
    //!
    //! \return The error BlockRewardRules::Check() reports, or an empty string if it accepts the block.
    //!
    std::string JudgeBlockPayingMRC(
        const GRC::MRC& mrc,
        const int block_version,
        const std::vector<CTxOut>& mrc_outputs) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
    {
        return JudgeBlockPayingMRCs({mrc}, block_version, mrc_outputs);
    }

    //! As JudgeBlockPayingMRC(), for a block that pays each of \p mrcs, which name different CPIDs.
    //! With \p with_superblock the block's claim carries a superblock as well.
    std::string JudgeBlockPayingMRCs(
        const std::vector<GRC::MRC>& mrcs,
        const int block_version,
        const std::vector<CTxOut>& mrc_outputs,
        const bool with_superblock = false) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
    {
        const CAmount stake = 100 * COIN;

        CBlock block;
        block.nVersion = block_version;
        block.nTime = pindex->nTime + 64;

        GRC::Claim claim;
        std::vector<CTransaction> mrc_txs;

        for (const GRC::MRC& mrc : mrcs) {
            CMutableTransaction mrc_tx;
            mrc_tx.nTime = block.nTime;
            mrc_tx.vContracts.emplace_back(GRC::MakeContract<GRC::MRC>(3, GRC::ContractAction::ADD, mrc));

            mrc_txs.emplace_back(mrc_tx);
            claim.m_mrc_tx_map[*mrc.m_mining_id.TryCpid()] = mrc_txs.back().GetHash();
        }

        if (with_superblock) {
            GRC::Superblock superblock;
            superblock.m_cpids.Add(cpid, GRC::Magnitude::RoundFrom(1));
            superblock.m_projects.Add("project", GRC::Superblock::ProjectStats(1, 1, 1));
            BOOST_REQUIRE(superblock.WellFormed());

            claim.m_superblock.Replace(std::move(superblock));
        }

        CMutableTransaction coinbase;
        coinbase.vContracts.emplace_back(GRC::MakeContract<GRC::Claim>(3, GRC::ContractAction::ADD, claim));

        CKey stake_key;
        stake_key.MakeNewKey(false);

        CScript stake_script;
        stake_script.SetDestination(stake_key.GetPubKey().GetID());

        CMutableTransaction coinstake;
        coinstake.vin.resize(1);
        coinstake.vout.resize(1);
        coinstake.vout[0].SetEmpty();
        coinstake.vout.emplace_back(stake, stake_script);

        for (const CTxOut& output : mrc_outputs) {
            coinstake.vout.push_back(output);
        }

        block.vtx.push_back(CTransaction(coinbase));
        block.vtx.push_back(CTransaction(coinstake));

        for (const CTransaction& mrc_tx : mrc_txs) {
            block.vtx.push_back(mrc_tx);
        }

        uint256 block_hash = InsecureRand256();
        CBlockIndex index;
        index.phashBlock = &block_hash;
        index.pprev = pindex;
        index.nHeight = pindex->nHeight + 1;
        index.nVersion = block_version;
        index.nTime = block.nTime;

        std::string error;

        if (GRC::BlockRewardRules(block, &index, stake, 0, 0, 0).Check(error)) {
            return {};
        }

        return error;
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

// The reward blocks are recorded and forgotten through the tally, as block connection and disconnection do.
// Forgetting a reward puts the account's last reward block back to where recording had it before.
BOOST_AUTO_TEST_CASE(forgetting_a_reward_looks_for_a_block_s_mrcs_before_its_stake)
{
    CBlockIndex* const later = pindex;
    CBlockIndex* const both = pindex->pprev->pprev;

    // The CPID is recorded on the stake of two blocks, and on an MRC of the first of them.
    both->SetResearcherContext(cpid, 72, 0.0);
    both->AddMRCResearcherContext(cpid, 72, 0.0);
    later->SetResearcherContext(cpid, 72, 0.0);

    #if defined(__clang__)
    #pragma clang diagnostic push
    #pragma clang diagnostic ignored "-Wthread-safety-analysis"
    #endif
    for (CBlockIndex* index = pindexGenesisBlock; index != later; index = index->pnext) {
        GRC::Tally::RecordRewardBlock(index);
    }
    #if defined(__clang__)
    #pragma clang diagnostic pop
    #endif

    // A block's stake is recorded first and its MRCs second, and an MRC is recorded at the block before.
    BOOST_REQUIRE(account.m_last_block_ptr == both->pprev);

    GRC::Tally::RecordRewardBlock(later);
    BOOST_REQUIRE(account.m_last_block_ptr == later);

    GRC::Tally::ForgetRewardBlock(later);
    BOOST_CHECK(account.m_last_block_ptr == both->pprev);

    GRC::Tally::ForgetRewardBlock(both);
    BOOST_CHECK(account.m_last_block_ptr == nullptr);

    account.m_last_block_ptr = account.m_first_block_ptr;
}

BOOST_AUTO_TEST_CASE(it_has_proper_fees_for_newbies)
{
    GRC::MRC mrc(1);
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
    GRC::MRC mrc(1);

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

    BOOST_CHECK(CreateRestOfTheBlock(block, mtxCoinbase, mtxCoinstake, pindex->pprev, mrc_map, false));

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

// The quote also measures the request against the mempool's MRC queue, with
// GRC::MeasureMRCQueue at the fee the request would carry: the minimum fee
// unboosted, the boosted fee once the boosted rerun has set it. The queue built
// here gives the head, tail and pay-limit fees three different values, and a
// position that is not the queue length.
BOOST_AUTO_TEST_CASE(the_gui_cache_quote_carries_the_queue_position)
{
    // The fixture's StateGuard leaves the mempool as it is; this one empties it
    // on entry and on exit, so no entry for the fixture's CPID outlives the case.
    grc_test::MempoolStateGuard mempool_guard;

    // Regtest opens the MRC version gate on this mock chain. The accrual is
    // large enough that the minimum fee is not rounded away.
    SelectParams(CBaseChainParams::REGTEST);
    account.m_accrual = 1000 * COIN;
    g_previous_block_time = GetAdjustedTime();

    LOCK(cs_main);
    pindexBest = pindex->pprev;
    nBestHeight = pindexBest->nHeight;

    interfaces::GuiStateSnapshot current;
    current.out_of_sync = false;
    current.has_researcher = true;
    current.researcher.has_active_beacon = true;

    const node::GuiCache::Compute compute = node::MakeProductionCompute();

    // The empty pool gives the request's minimum fee m, the reward r and the
    // block's MRC output limit L.
    const interfaces::MRCSnapshot empty = compute.mrc_quote(0, current);
    BOOST_REQUIRE_MESSAGE(!empty.create_error, empty.create_error_msg);
    const CAmount m = empty.min_fee;
    const CAmount r = empty.reward;
    const int L = empty.output_limit;
    BOOST_REQUIRE_GE(L, 1);
    BOOST_REQUIRE_GE(m, 3);
    BOOST_REQUIRE_GE(r - m, L + 3);

    // L + 1 foreign entries above m (m + 2 to m + L + 2), one foreign entry
    // below it (m - 1), then the fixture's own CPID at m - 2, the tail.
    for (int i = 0; i <= L; ++i) {
        const CTransaction tx = MakeMrcTx(GRC::Cpid(InsecureRandBytes(16)), m + 2 + i);
        BOOST_REQUIRE(mempool.addUnchecked(tx.GetHash(), MakeEntry(tx)));
    }
    const CTransaction below = MakeMrcTx(GRC::Cpid(InsecureRandBytes(16)), m - 1);
    BOOST_REQUIRE(mempool.addUnchecked(below.GetHash(), MakeEntry(below)));
    const CTransaction own = MakeMrcTx(cpid, m - 2);
    BOOST_REQUIRE(mempool.addUnchecked(own.GetHash(), MakeEntry(own)));

    // The pay-limit slot is descending index L - 1. Head, tail and pay limit
    // differ from one another, and pos (L + 1) differs from the length (L + 3).
    const CAmount head = m + L + 2;
    const CAmount tail = m - 2;
    const CAmount pay_limit = m + 3;
    BOOST_REQUIRE(head != tail && head != pay_limit && tail != pay_limit);

    // Unboosted, the request carries m: the L + 1 entries above it are ahead,
    // and the m - 1 entry is ahead of the own entry but below the fee.
    const interfaces::MRCSnapshot quote = compute.mrc_quote(0, current);
    BOOST_REQUIRE_MESSAGE(!quote.create_error, quote.create_error_msg);
    BOOST_CHECK_EQUAL(quote.queue_length, L + 3);
    BOOST_CHECK_EQUAL(quote.pos, L + 1);
    BOOST_CHECK_EQUAL(quote.found_in_queue, true);
    BOOST_CHECK_EQUAL(quote.queue_head_fee, head);
    BOOST_CHECK_EQUAL(quote.queue_tail_fee, tail);
    BOOST_CHECK_EQUAL(quote.queue_pay_limit_fee, pay_limit);

    // The same six values as the function gives for the mempool's queue.
    const GRC::MRCQueuePosition measured = GRC::MeasureMRCQueue(mempool.GetMRCQueue(), cpid, m, L);
    BOOST_CHECK_EQUAL(quote.queue_length, measured.queue_length);
    BOOST_CHECK_EQUAL(quote.pos, measured.pos);
    BOOST_CHECK_EQUAL(quote.found_in_queue, measured.found);
    BOOST_CHECK_EQUAL(quote.queue_head_fee, measured.head_fee);
    BOOST_CHECK_EQUAL(quote.queue_tail_fee, measured.tail_fee);
    BOOST_CHECK_EQUAL(quote.queue_pay_limit_fee, measured.pay_limit_fee);

    // Boosted to the reward r, above the head, the request has nothing ahead.
    // CreateMRC takes a fee up to the reward, inclusive.
    const interfaces::MRCSnapshot boosted = compute.mrc_quote(r - m, current);
    BOOST_REQUIRE_MESSAGE(!boosted.boosted_fee_error, boosted.boosted_fee_error_msg);
    BOOST_CHECK_EQUAL(boosted.pos, 0);
    BOOST_CHECK_EQUAL(boosted.found_in_queue, true);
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

// GRC::MeasureMRCQueue on queues built by hand, fees in satoshis. pos counts
// the entries ahead of the own entry whose fee is at least the request's, so a
// tie counts and an entry after the own one does not. The pay limit is the fee
// at index min(size, limit) - 1, capped at the head fee.
BOOST_AUTO_TEST_CASE(the_queue_position_counts_ties_ahead_of_the_own_entry)
{
    using Queue = std::vector<std::pair<CAmount, GRC::Cpid>>;
    const auto make_cpid = [](unsigned char byte) { return GRC::Cpid(std::vector<unsigned char>(16, byte)); };
    const GRC::Cpid a = make_cpid(0x0a);
    const GRC::Cpid b = make_cpid(0x0b);
    const GRC::Cpid c = make_cpid(0x0c);
    const GRC::Cpid d = make_cpid(0x0d);
    const GRC::Cpid e = make_cpid(0x0e);

    // An empty queue: nothing ahead, and all three fees are 0.
    {
        const GRC::MRCQueuePosition q = GRC::MeasureMRCQueue(Queue{}, a, 4, 2);
        BOOST_CHECK_EQUAL(q.queue_length, 0);
        BOOST_CHECK_EQUAL(q.pos, 0);
        BOOST_CHECK_EQUAL(q.found, false);
        BOOST_CHECK_EQUAL(q.head_fee, 0);
        BOOST_CHECK_EQUAL(q.tail_fee, 0);
        BOOST_CHECK_EQUAL(q.pay_limit_fee, 0);
    }

    // No own entry: 5 and 4 are at least the fee 4 (a tie counts), 3 is not.
    // The pay limit is queue[1].
    {
        const GRC::MRCQueuePosition q = GRC::MeasureMRCQueue(Queue{{5, a}, {4, b}, {3, c}}, d, 4, 2);
        BOOST_CHECK_EQUAL(q.queue_length, 3);
        BOOST_CHECK_EQUAL(q.pos, 2);
        BOOST_CHECK_EQUAL(q.found, false);
        BOOST_CHECK_EQUAL(q.head_fee, 5);
        BOOST_CHECK_EQUAL(q.tail_fee, 3);
        BOOST_CHECK_EQUAL(q.pay_limit_fee, 4);
    }

    // The own entry is present: above the head nothing is ahead; at the head
    // fee the head counts.
    {
        const GRC::MRCQueuePosition q = GRC::MeasureMRCQueue(Queue{{5, a}, {4, d}}, d, 6, 2);
        BOOST_CHECK_EQUAL(q.pos, 0);
        BOOST_CHECK_EQUAL(q.found, true);
    }
    {
        const GRC::MRCQueuePosition q = GRC::MeasureMRCQueue(Queue{{5, a}, {4, d}}, d, 5, 2);
        BOOST_CHECK_EQUAL(q.pos, 1);
        BOOST_CHECK_EQUAL(q.found, true);
    }

    // Ties: both entries at the request's fee count; above it neither does.
    {
        const GRC::MRCQueuePosition q = GRC::MeasureMRCQueue(Queue{{4, a}, {4, b}}, c, 4, 2);
        BOOST_CHECK_EQUAL(q.pos, 2);
    }
    {
        const GRC::MRCQueuePosition q = GRC::MeasureMRCQueue(Queue{{4, a}, {4, b}}, c, 5, 2);
        BOOST_CHECK_EQUAL(q.pos, 0);
    }

    // An entry after the own one is not counted, though its fee is the
    // request's.
    {
        const GRC::MRCQueuePosition q = GRC::MeasureMRCQueue(Queue{{5, a}, {4, d}, {3, e}}, d, 3, 2);
        BOOST_CHECK_EQUAL(q.pos, 1);
        BOOST_CHECK_EQUAL(q.found, true);
    }

    // A limit inside the queue takes the slot at limit - 1; a limit beyond it
    // takes the last entry.
    const Queue four{{9, a}, {7, b}, {5, c}, {3, d}};
    {
        const GRC::MRCQueuePosition q = GRC::MeasureMRCQueue(four, e, 1, 2);
        BOOST_CHECK_EQUAL(q.queue_length, 4);
        BOOST_CHECK_EQUAL(q.pay_limit_fee, 7);
    }
    {
        const GRC::MRCQueuePosition q = GRC::MeasureMRCQueue(four, e, 1, 10);
        BOOST_CHECK_EQUAL(q.queue_length, 4);
        BOOST_CHECK_EQUAL(q.pay_limit_fee, 3);
    }

    // A limit of 0 has no paid slot: the pay limit is the head fee.
    {
        const GRC::MRCQueuePosition q = GRC::MeasureMRCQueue(Queue{{5, a}}, b, 1, 0);
        BOOST_CHECK_EQUAL(q.pay_limit_fee, 5);
        BOOST_CHECK_EQUAL(q.head_fee, 5);
        BOOST_CHECK_EQUAL(q.tail_fee, 5);
    }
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

BOOST_AUTO_TEST_CASE(an_mrc_is_eligible_beside_a_claim_for_another_cpid)
{
    GRC::MRC mrc;
    mrc.m_mining_id = cpid;
    mrc.m_fee = 28;

    const GRC::Cpid other_cpid(InsecureRandBytes(16));
    BOOST_REQUIRE(other_cpid != cpid);

    BOOST_CHECK(GRC::MRCEligibleForClaim(other_cpid, mrc));
}

BOOST_AUTO_TEST_CASE(an_mrc_is_eligible_beside_a_noncruncher_claim)
{
    GRC::MRC mrc;
    mrc.m_mining_id = cpid;
    mrc.m_fee = 28;

    // A non-cruncher claim names no CPID.
    BOOST_CHECK(GRC::MRCEligibleForClaim(GRC::MiningId::ForNoncruncher().TryCpid(), mrc));
}

BOOST_AUTO_TEST_CASE(an_mrc_is_not_eligible_beside_a_claim_for_its_own_cpid)
{
    GRC::MRC mrc;
    mrc.m_mining_id = cpid;

    BOOST_CHECK(!GRC::MRCEligibleForClaim(cpid, mrc));
}

BOOST_AUTO_TEST_CASE(an_mrc_that_names_no_cpid_is_not_eligible)
{
    GRC::MRC mrc;
    mrc.m_mining_id = GRC::MiningId::ForNoncruncher();

    BOOST_CHECK(!GRC::MRCEligibleForClaim(cpid, mrc));
    BOOST_CHECK(!GRC::MRCEligibleForClaim(GRC::MiningId::ForNoncruncher().TryCpid(), mrc));
}


// The foundation's share of an MRC's fee is the fee times the foundation's allocation, in whole Halfords. An MRC
// whose fee leaves no share is not eligible. The two MRCs here are valid in every other respect.
BOOST_AUTO_TEST_CASE(an_mrc_whose_fee_leaves_the_foundation_no_share_is_not_eligible)
{
    LOCK(cs_main);

    account.m_accrual = 72;

    BOOST_REQUIRE(FoundationSideStakeAllocation() == Fraction(4, 5));

    const GRC::Cpid other_cpid(InsecureRandBytes(16));
    BOOST_REQUIRE(other_cpid != cpid);

    // Two MRCs whose fee times the foundation's allocation is below one Halford.
    for (const GRC::MRC& mrc : {SignedMRC(2, 0), SignedMRC(1, 1)}) {
        BOOST_REQUIRE_EQUAL(mrc.ComputeMRCFee(), 0);
        BOOST_REQUIRE(ValidateMRC(pindex, mrc));

        BOOST_CHECK(!GRC::MRCEligibleForClaim(other_cpid, mrc));
        BOOST_CHECK(!GRC::MRCEligibleForClaim(GRC::MiningId::ForNoncruncher().TryCpid(), mrc));
    }
}

BOOST_AUTO_TEST_CASE(an_mrc_whose_fee_leaves_the_foundation_a_share_is_eligible)
{
    LOCK(cs_main);

    account.m_accrual = 72;

    const GRC::Cpid other_cpid(InsecureRandBytes(16));
    BOOST_REQUIRE(other_cpid != cpid);

    // Two MRCs whose fee times the foundation's allocation is at least one Halford.
    for (const GRC::MRC& mrc : {SignedMRC(2, 2), SignedMRC(72, 28)}) {
        BOOST_REQUIRE(ValidateMRC(pindex, mrc));

        BOOST_CHECK(GRC::MRCEligibleForClaim(other_cpid, mrc));
        BOOST_CHECK(GRC::MRCEligibleForClaim(GRC::MiningId::ForNoncruncher().TryCpid(), mrc));
    }
}

// A block pays MRCs of one version: version 2 from block version 15 and version 1 below it. The version is that of
// the block after the MRC's last block.
BOOST_AUTO_TEST_CASE(an_mrc_is_of_the_version_of_the_block_that_pays_it)
{
    LOCK(cs_main);

    account.m_accrual = 72;

    const auto signed_mrc = [&](const uint32_t version) {
        GRC::MRC mrc(version);
        mrc.m_mining_id = cpid;
        mrc.m_client_version = "6.0.0.0";
        mrc.m_last_block_hash = pindex->GetBlockHash();
        mrc.m_research_subsidy = 72;
        mrc.m_fee = 28;

        BOOST_REQUIRE(mrc.Sign(key));
        BOOST_REQUIRE(mrc.WellFormed());

        return mrc;
    };

    BOOST_CHECK_EQUAL(GRC::MRC::VersionForBlock(pindex->nHeight + 1), 1U);
    BOOST_CHECK(ValidateMRC(pindex, signed_mrc(1)));
    BOOST_CHECK(!ValidateMRC(pindex, signed_mrc(2)));

    {
        // Block version 15 from the block that pays the MRC.
        grc_test::V15HeightGuard v15(pindex->nHeight + 1);

        BOOST_CHECK_EQUAL(GRC::MRC::VersionForBlock(pindex->nHeight + 1), 2U);
        BOOST_CHECK(ValidateMRC(pindex, signed_mrc(2)));
        BOOST_CHECK(!ValidateMRC(pindex, signed_mrc(1)));
    }

    {
        // Block version 15 from the block after that: the block that pays the MRC is still below it.
        grc_test::V15HeightGuard v15(pindex->nHeight + 2);

        BOOST_CHECK(ValidateMRC(pindex, signed_mrc(1)));
        BOOST_CHECK(!ValidateMRC(pindex, signed_mrc(2)));
    }
}

// The signature of a version 2 MRC covers every field of the payload.
BOOST_AUTO_TEST_CASE(a_version_2_mrc_s_signature_covers_every_field)
{
    LOCK(cs_main);

    account.m_accrual = 72;

    grc_test::V15HeightGuard v15(pindex->nHeight + 1);

    const GRC::MRC mrc = SignedMRC(72, 28);
    BOOST_REQUIRE_EQUAL(mrc.m_version, 2U);
    BOOST_REQUIRE(ValidateMRC(pindex, mrc));

    GRC::MRC less_subsidy = mrc;
    less_subsidy.m_research_subsidy = mrc.m_fee;
    BOOST_CHECK(!ValidateMRC(pindex, less_subsidy));

    GRC::MRC other_client = mrc;
    other_client.m_client_version = "6.0.0.1";
    BOOST_CHECK(!ValidateMRC(pindex, other_client));

    GRC::MRC other_organization = mrc;
    other_organization.m_organization = "organization";
    BOOST_CHECK(!ValidateMRC(pindex, other_organization));

    GRC::MRC more_fee = mrc;
    more_fee.m_fee = mrc.m_fee + 1;
    BOOST_CHECK(!ValidateMRC(pindex, more_fee));
}

// The wallet makes an MRC of the version of the block that would pay it.
BOOST_AUTO_TEST_CASE(createmrc_makes_the_version_of_the_block_that_pays)
{
    account.m_accrual = 72;

    LOCK2(cs_main, wallet->cs_wallet);

    {
        GRC::MRC mrc;
        CAmount reward{0}, fee{0};
        GRC::CreateMRC(pindex->pprev, mrc, reward, fee, wallet);

        BOOST_CHECK_EQUAL(mrc.m_version, 1U);
        BOOST_CHECK(ValidateMRC(pindex->pprev, mrc));
    }

    {
        grc_test::V15HeightGuard v15(pindex->pprev->nHeight + 1);

        GRC::MRC mrc;
        CAmount reward{0}, fee{0};
        GRC::CreateMRC(pindex->pprev, mrc, reward, fee, wallet);

        BOOST_CHECK_EQUAL(mrc.m_version, 2U);
        BOOST_CHECK(ValidateMRC(pindex->pprev, mrc));
    }
}

// Block validation judges a block that pays one MRC. The coinstake's outputs after the stake are named in each case.
BOOST_AUTO_TEST_CASE(a_block_that_pays_an_mrc_with_a_foundation_share_is_accepted)
{
    LOCK(cs_main);

    account.m_accrual = 72;

    // Subsidy 72, fee 28: 44 to the researcher, 28 * 4 / 5 = 22 to the foundation, and 6 to the staker, who here
    // does not take them.
    const GRC::MRC mrc = SignedMRC(72, 28);
    BOOST_REQUIRE(ValidateMRC(pindex, mrc));

    for (const int block_version : {14, 15}) {
        BOOST_CHECK_EQUAL(JudgeBlockPayingMRC(mrc, block_version, {FoundationOutput(22), BeaconOutput(44)}), "");
    }
}

// From block version 15 a block may not pay an MRC whose fee leaves the foundation no share: validation applies the
// rule the miner selects by.
BOOST_AUTO_TEST_CASE(a_block_that_pays_an_mrc_with_no_foundation_share_is_refused_from_v15)
{
    LOCK(cs_main);

    account.m_accrual = 72;

    const std::string refusal = strprintf("MRC for CPID %s leaves the foundation no share of its fee", cpid.ToString());

    const GRC::MRC no_fee = SignedMRC(2, 0);
    BOOST_REQUIRE(ValidateMRC(pindex, no_fee));

    BOOST_CHECK_EQUAL(JudgeBlockPayingMRC(no_fee, 15, {BeaconOutput(2)}), refusal);
    BOOST_CHECK_EQUAL(JudgeBlockPayingMRC(no_fee, 15, {FoundationOutput(0), BeaconOutput(2)}), refusal);

    const GRC::MRC all_fee = SignedMRC(1, 1);
    BOOST_REQUIRE(ValidateMRC(pindex, all_fee));

    BOOST_CHECK_EQUAL(JudgeBlockPayingMRC(all_fee, 15, {}), refusal);
    BOOST_CHECK_EQUAL(JudgeBlockPayingMRC(all_fee, 15, {FoundationOutput(0)}), refusal);
}


// From block version 15 a block's MRCs are paid at different addresses, the rule the miner selects by.
BOOST_AUTO_TEST_CASE(a_block_that_pays_two_mrcs_at_one_address_is_refused_from_v15)
{
    LOCK(cs_main);

    account.m_accrual = 72;

    const GRC::Cpid other_cpid = AddCpidWithFixtureKey();

    // Two MRCs, one for each CPID. Each is due 44, and the foundation 22 of each fee of 28.
    const GRC::MRC mrc = SignedMRC(72, 28);
    const GRC::MRC other_mrc = SignedMRC(other_cpid, 72, 28);
    BOOST_REQUIRE(ValidateMRC(pindex, mrc));
    BOOST_REQUIRE(ValidateMRC(pindex, other_mrc));

    // The coinstake carries the foundation's output and an output for each MRC.
    const std::string error = JudgeBlockPayingMRCs(
        {mrc, other_mrc}, 15, {FoundationOutput(44), BeaconOutput(22), BeaconOutput(22)});

    GRC::Tally::RemoveAccount(other_cpid);

    // The MRCs are judged in the order of the block's transactions, so the second is the one refused.
    BOOST_CHECK_EQUAL(error, strprintf("MRC for CPID %s is paid at an address another MRC of the block is paid at",
                                       other_cpid.ToString()));
}

// From block version 15 a block that carries a superblock pays no MRC, the rule the miner builds by.
BOOST_AUTO_TEST_CASE(a_block_that_carries_a_superblock_and_pays_an_mrc_is_refused_from_v15)
{
    LOCK(cs_main);

    account.m_accrual = 72;

    const GRC::MRC mrc = SignedMRC(72, 28);
    BOOST_REQUIRE(ValidateMRC(pindex, mrc));

    const std::vector<CTxOut> outputs = {FoundationOutput(22), BeaconOutput(44)};

    BOOST_CHECK_EQUAL(JudgeBlockPayingMRCs({mrc}, 15, outputs, /* with_superblock */ true),
                      "A block that carries a superblock lists MRCs in its claim: 1");

    // A block version 15 block that carries no superblock pays the same MRC.
    BOOST_CHECK_EQUAL(JudgeBlockPayingMRCs({mrc}, 15, outputs), "");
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
        GRC::MRC mrc(GRC::MRC::VersionForBlock(pindex->nHeight + 1));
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

    GRC::MRC mrc(GRC::MRC::VersionForBlock(pindex->nHeight + 1));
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

BOOST_AUTO_TEST_CASE(payout_seconds_count_down_the_zero_payout_interval)
{
    LOCK(cs_main);
    const int64_t zero = 14 * 24 * 60 * 60; // The mainnet MRCZeroPaymentInterval.

    // Halfway through the interval, half an interval to a positive payout.
    BOOST_CHECK_EQUAL(GRC::MRCSecondsUntilPayable(GRC::CpidOption(), 1000, 1000 + zero / 2, zero), zero / 2);

    // At the end of the interval the fee is a fraction of the accrual again,
    // and past it a new claim pays now.
    BOOST_CHECK_EQUAL(GRC::MRCSecondsUntilPayable(GRC::CpidOption(), 1000, 1000 + zero, zero), 0);
    BOOST_CHECK_EQUAL(GRC::MRCSecondsUntilPayable(GRC::CpidOption(), 1000, 1000 + zero + 12345, zero), 0);

    // A reference time at or before the last reward (block-time skew) counts as
    // no interval elapsed: the whole wait remains.
    BOOST_CHECK_EQUAL(GRC::MRCSecondsUntilPayable(GRC::CpidOption(), 1000, 1000, zero), zero);
    BOOST_CHECK_EQUAL(GRC::MRCSecondsUntilPayable(GRC::CpidOption(), 1000, 900, zero), zero);

    // No reward time and no CPID to fall back to a beacon with, or no
    // consensus interval, gives no estimate. (With a CPID the same fallback
    // ComputeMRCFee uses - the active beacon's age - is what these helpers
    // measure through the shared MRCPaymentInterval; the empty CPID keeps
    // these cases on the reward-time term alone.)
    BOOST_CHECK_EQUAL(GRC::MRCSecondsUntilPayable(GRC::CpidOption(), 0, 1000, zero), -1);
    BOOST_CHECK_EQUAL(GRC::MRCSecondsUntilPayable(GRC::CpidOption(), 1000, 1000, 0), -1);
}

BOOST_AUTO_TEST_CASE(submit_zone_splits_rejected_zero_payout_and_payable)
{
    LOCK(cs_main);
    const int64_t zero = 14 * 24 * 60 * 60; // The mainnet MRCZeroPaymentInterval.

    // Under half the interval the mempool rejects the claim outright.
    BOOST_CHECK(GRC::MRCGetSubmitZone(GRC::CpidOption(), 1000, 1000, zero) == GRC::MRCSubmitZone::REJECTED);
    BOOST_CHECK(GRC::MRCGetSubmitZone(GRC::CpidOption(), 1000, 900, zero) == GRC::MRCSubmitZone::REJECTED);
    BOOST_CHECK(GRC::MRCGetSubmitZone(GRC::CpidOption(), 1000, 1000 + zero / 2 - 1, zero)
                == GRC::MRCSubmitZone::REJECTED);

    // From exactly half the interval the network accepts the claim, but inside
    // the full interval ComputeMRCFee fees the whole accrual: zero net payout.
    BOOST_CHECK(GRC::MRCGetSubmitZone(GRC::CpidOption(), 1000, 1000 + zero / 2, zero)
                == GRC::MRCSubmitZone::ZERO_PAYOUT);
    BOOST_CHECK(GRC::MRCGetSubmitZone(GRC::CpidOption(), 1000, 1000 + zero - 1, zero)
                == GRC::MRCSubmitZone::ZERO_PAYOUT);

    // At and past the full interval a claim pays a positive amount.
    BOOST_CHECK(GRC::MRCGetSubmitZone(GRC::CpidOption(), 1000, 1000 + zero, zero) == GRC::MRCSubmitZone::PAYABLE);
    BOOST_CHECK(GRC::MRCGetSubmitZone(GRC::CpidOption(), 1000, 1000 + zero + 1, zero) == GRC::MRCSubmitZone::PAYABLE);

    // No reward time with no CPID to fall back to a beacon with (the
    // MRCPaymentInterval rule shared with ComputeMRCFee), or no interval:
    // no zone is derivable here.
    BOOST_CHECK(GRC::MRCGetSubmitZone(GRC::CpidOption(), 0, 1000, zero) == GRC::MRCSubmitZone::UNKNOWN);
    BOOST_CHECK(GRC::MRCGetSubmitZone(GRC::CpidOption(), 1000, 1000, 0) == GRC::MRCSubmitZone::UNKNOWN);
}
// The beacon-age fallback of the shared payment-interval rule, driven with a
// real CPID: the cases above pass an empty CPID, so they can only exercise
// the reward-time term. This takes MRCPaymentInterval - and through it the
// two display helpers - through the fallback branch ComputeMRCFee uses for a
// researcher with no paid reward, with the fixture's active beacon behind it.
BOOST_AUTO_TEST_CASE(payment_interval_falls_back_to_the_beacon_age_for_a_real_cpid)
{
    LOCK(cs_main);

    const GRC::CpidOption researcher = cpid;
    const int64_t reference = pindex->nTime;

    // No reward time: the interval is the fixture beacon's age at the
    // reference time, the figure the fee rule measures.
    const std::optional<int64_t> age = GRC::MRCPaymentInterval(researcher, 0, reference);
    BOOST_REQUIRE(age.has_value());
    BOOST_CHECK_EQUAL(*age, beacon.Age(reference));

    // A reward time, whatever it is, wins over the beacon: the interval
    // measures from it.
    const std::optional<int64_t> from_reward =
        GRC::MRCPaymentInterval(researcher, reference - 1000, reference);
    BOOST_REQUIRE(from_reward.has_value());
    BOOST_CHECK_EQUAL(*from_reward, 1000);

    // The fallback needs a beacon to fall back to: no reward time and no
    // beacon answers no interval.
    BOOST_CHECK(!GRC::MRCPaymentInterval(GRC::CpidOption(), 0, reference).has_value());

    // The display helpers ride the same branch: with the fixture's beacon
    // answering, a researcher with no reward time gets a real countdown
    // and a real zone, not the no-data answers.
    const int64_t zero = 14 * 24 * 60 * 60; // The mainnet MRCZeroPaymentInterval.
    BOOST_CHECK_GE(GRC::MRCSecondsUntilPayable(researcher, 0, reference, zero), int64_t{0});
    BOOST_CHECK(GRC::MRCGetSubmitZone(researcher, 0, reference, zero) != GRC::MRCSubmitZone::UNKNOWN);
}

BOOST_AUTO_TEST_SUITE_END()
