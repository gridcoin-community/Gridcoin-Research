// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

// Tests for the coinstake construction pipeline: CreateGridcoinReward,
// CreateMRCRewards, SplitCoinStakeOutput, and round-trip serialization
// of the resulting transactions. These verify that the staking path
// produces correct outputs after CMutableTransaction conversion.

#include <boost/test/unit_test.hpp>

#include <key.h>
#include <miner.h>
#include <primitives/transaction.h>
#include <streams.h>
#include <gridcoin/beacon.h>
#include <gridcoin/claim.h>
#include <gridcoin/cpid.h>
#include <gridcoin/mrc.h>
#include <gridcoin/researcher.h>
#include <gridcoin/sidestake.h>
#include <gridcoin/tally.h>
#include <gridcoin/contract/contract.h>
#include <rpc/blockchain.h>
#include <test/state_guard.h>
#include <test/test_gridcoin.h>
#include <validation.h>
#include <wallet/wallet.h>

namespace {

// Reuses the fixture pattern from mrc_tests.cpp with additions for
// coinstake construction testing (pindexBest, sidestake config, etc.)
struct CoinstakeSetup {
    // First member: restores the tip globals, mock time and every argument
    // this fixture forces, after the members below are gone. The destructor
    // used to write empty strings back and leave pindexGenesisBlock pointing
    // at the index it had just freed.
    grc_test::StateGuard guard;

    CBlockIndex* pindex{nullptr};
    GRC::Cpid cpid = GRC::Cpid(InsecureRandBytes(16));
    GRC::ResearchAccount& account = GRC::Tally::CreateAccount(cpid);
    CWallet* wallet = new CWallet();
    GRC::Beacon beacon;
    CKey key;

    CoinstakeSetup()
    {
        GRC::GetBeaconRegistry().Reset();
        SelectParams(CBaseChainParams::MAIN);

        // Build a mock chain long enough for MRC interval requirements.
        uint256* phash = new uint256(InsecureRandBytes(32));
        pindex = GRC::MockBlockIndex::InsertBlockIndex(*phash);
        pindexGenesisBlock = pindex;
        pindex->nVersion = 12;
        pindex->phashBlock = phash;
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

        assert(pindex->nHeight >= 7);
        assert(pindex->nHeight < 179);

        CMutableTransaction tx;
        tx.nTime = pindexGenesisBlock->nTime;
        CTransaction ctx_tx(tx);

        key.MakeNewKey(false);

        {
            LOCK(wallet->cs_wallet);
            wallet->AddKey(key);
        }

        GRC::Contract contract = GRC::MakeContract<GRC::BeaconPayload>(
            GRC::ContractAction::ADD,
            cpid,
            key.GetPubKey()
        );

        account.m_first_block_ptr = pindexGenesisBlock;
        account.m_last_block_ptr = pindexGenesisBlock;

        GRC::GetBeaconRegistry().Add({contract, ctx_tx, pindexGenesisBlock});
        GRC::GetBeaconRegistry().ActivatePending(
            {key.GetPubKey().GetID()}, tx.nTime, uint256(), 0);
        beacon = *GRC::GetBeaconRegistry().TryActive(cpid, pindex->nTime);

        SetMockTime(1);

        gArgs.ForceSetArg("forcecpid", cpid.ToString());
        GRC::Researcher::Reload({}, {});

        // Set pindexBest for SplitCoinStakeOutput
        pindexBest = pindex;
    }

    ~CoinstakeSetup()
    {
        GRC::GetBeaconRegistry().Reset();
        GRC::GetSideStakeRegistry().ResetInMemoryOnly();

        gArgs.ForceSetArg("forcecpid", "");
        gArgs.ForceSetArg("email", "noncruncher");
        GRC::Researcher::Reload();
        gArgs.ForceSetArg("email", "");
        GRC::Tally::RemoveAccount(cpid);

        // The staking arguments, mock time and the tip pointers are restored
        // by `guard` once this destructor has freed the mock chain.
        for (CBlockIndex* tip = pindex; tip->pprev; tip = tip->pprev) {
            mapBlockIndex.erase(tip->GetBlockHash());
            delete tip->phashBlock;
        }

        mapBlockIndex.erase(pindexGenesisBlock->GetBlockHash());
        delete pindexGenesisBlock->phashBlock;
        delete wallet;
    }

    // Helper: build a minimal coinstake transaction with empty vout[0]
    // and a funded vout[1] using the fixture key.
    CMutableTransaction MakeCoinstake(CAmount stake_value)
    {
        CMutableTransaction mtx;
        mtx.nVersion = 2;
        mtx.nTime = pindex->nTime;
        mtx.vin.resize(1);
        mtx.vin[0].prevout = COutPoint(uint256(InsecureRandBytes(32)), 0);

        CTxOut empty;
        empty.SetEmpty();
        mtx.vout.push_back(empty);

        CScript scriptPubKey;
        scriptPubKey << OP_DUP << OP_HASH160
                     << key.GetPubKey().GetID()
                     << OP_EQUALVERIFY << OP_CHECKSIG;
        mtx.vout.push_back(CTxOut(stake_value, scriptPubKey));

        return mtx;
    }

    // Helper: build a minimal coinbase transaction.
    CMutableTransaction MakeCoinbase(CAmount fees = 0)
    {
        CMutableTransaction mtx;
        mtx.nVersion = 2;
        mtx.nTime = pindex->nTime;
        mtx.vin.resize(1);
        mtx.vin[0].prevout.SetNull();
        mtx.vin[0].scriptSig = CScript() << 0;
        mtx.vout.push_back(CTxOut(fees, CScript()));

        return mtx;
    }

    // Helper: build a CBlock with version 12 and the given coinbase/coinstake.
    CBlock MakeBlock()
    {
        CBlock block;
        block.nVersion = 12;
        block.nTime = pindex->nTime;
        block.vtx.resize(2);

        return block;
    }
};

//! The number of outputs of a transaction that pay to the given script.
size_t CountOutputsTo(const CMutableTransaction& tx, const CScript& script)
{
    size_t count = 0;

    for (const CTxOut& out : tx.vout) {
        if (out.scriptPubKey == script) ++count;
    }

    return count;
}

//! The summed value of the outputs of a transaction that pay to the given script.
CAmount SumOutputsTo(const CMutableTransaction& tx, const CScript& script)
{
    CAmount sum = 0;

    for (const CTxOut& out : tx.vout) {
        if (out.scriptPubKey == script) sum += out.nValue;
    }

    return sum;
}

//! A mandatory sidestake contract in the form addkey builds: contract v3, payload v1. The same helper as in the
//! sidestake registry tests, where it is local to that file.
GRC::Contract MakeSideStakeContract(const GRC::ContractAction action,
                                    const CTxDestination& destination,
                                    const GRC::Allocation& allocation)
{
    return GRC::MakeContract<GRC::SideStakePayload>(
                uint32_t {3},
                action,
                uint32_t {1},
                destination,
                allocation,
                std::string {},
                GRC::MandatorySideStake::MandatorySideStakeStatus::MANDATORY);
}

//! Commit a mandatory sidestake to the registry as connecting a block at the given height would.
void CommitSideStake(const CTxDestination& destination, const GRC::Allocation& allocation, const int height)
{
    LOCK(cs_main);

    const GRC::Contract contract = MakeSideStakeContract(GRC::ContractAction::ADD, destination, allocation);

    CMutableTransaction mtx;
    mtx.vContracts.push_back(contract);
    const CTransaction tx(mtx);

    CBlockIndex index {};
    index.nHeight = height;

    GRC::GetSideStakeRegistry().Add({contract, tx, &index});
}

} // anonymous namespace

BOOST_FIXTURE_TEST_SUITE(coinstake_construction_tests, CoinstakeSetup)

// --------------------------------------------------------------------------
// Test 1: Pure structural — verify coinstake detection and round-trip.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(basic_coinstake_structure)
{
    CMutableTransaction mtx = MakeCoinstake(10000 * COIN);

    CTransaction ctx(mtx);
    BOOST_CHECK(ctx.IsCoinStake());
    BOOST_CHECK(!ctx.IsCoinBase());
    BOOST_CHECK_EQUAL(ctx.vout.size(), 2u);
    BOOST_CHECK(ctx.vout[0].IsEmpty());
    BOOST_CHECK_EQUAL(ctx.vout[1].nValue, 10000 * COIN);

    // Round-trip serialize/deserialize
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << ctx;
    CTransaction ctx2;
    ss >> ctx2;

    BOOST_CHECK(ctx2.GetHash() == ctx.GetHash());
    BOOST_CHECK(ctx2.IsCoinStake());
}

// --------------------------------------------------------------------------
// Test 2: CreateGridcoinReward adds reward to coinstake.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(gridcoin_reward_application)
{
    account.m_accrual = 72;

    CMutableTransaction coinbase = MakeCoinbase(1000); // 1000 Halfords fee
    CMutableTransaction coinstake = MakeCoinstake(5000 * COIN);
    CBlock block = MakeBlock();

    CAmount original_stake = coinstake.vout[1].nValue;
    int64_t nReward = 0;
    GRC::Claim claim;

    LOCK(cs_main);
    BOOST_CHECK(CreateGridcoinReward(coinbase, coinstake, block, pindex->pprev, nReward, claim));

    // Reward should be positive (block subsidy + fees at minimum)
    BOOST_CHECK(nReward > 0);
    BOOST_CHECK(claim.m_block_subsidy > 0);

    // Coinstake output should have increased by the reward
    BOOST_CHECK_EQUAL(coinstake.vout[1].nValue, original_stake + nReward);

    // Coinbase fees should have been emptied
    BOOST_CHECK(coinbase.vout[0].IsEmpty());
}

// --------------------------------------------------------------------------
// Test 3: CreateMRCRewards appends MRC outputs and embeds claim contract.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(mrc_outputs_appended)
{
    account.m_accrual = 72;

    CMutableTransaction coinbase = MakeCoinbase();
    CMutableTransaction coinstake = MakeCoinstake(5000 * COIN);
    CBlock block = MakeBlock();
    block.vtx.resize(2);

    std::map<GRC::Cpid, std::pair<uint256, GRC::MRC>> mrc_map;
    std::map<GRC::Cpid, uint256> mrc_tx_map;

    LOCK2(cs_main, wallet->cs_wallet);

    // First create the reward so the claim is populated
    int64_t nReward = 0;
    GRC::Claim claim;
    BOOST_CHECK(CreateGridcoinReward(coinbase, coinstake, block, pindex->pprev, nReward, claim));

    // Create an MRC
    BOOST_CHECK(CreateRestOfTheBlock(block, coinbase, coinstake, pindex->pprev, mrc_map, false));

    GRC::MRC mrc;
    CAmount mrc_reward{0}, mrc_fee{0};
    GRC::CreateMRC(pindex->pprev, mrc, mrc_reward, mrc_fee, wallet);
    mrc_map[cpid] = {uint256{}, mrc};

    uint32_t claim_contract_version = 2;
    size_t vout_before = coinstake.vout.size();

    BOOST_CHECK(CreateMRCRewards(coinbase, coinstake, block, mrc_map, mrc_tx_map,
                                 nReward, claim_contract_version, claim, wallet));

    // MRC outputs should have been appended to coinstake
    BOOST_CHECK(coinstake.vout.size() > vout_before);

    // Coinbase should now have the claim contract
    BOOST_CHECK(!coinbase.vContracts.empty());
}

// --------------------------------------------------------------------------
// Test 4: SplitCoinStakeOutput splits large stakes into multiple outputs.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(split_coinstake_distributes_reward)
{
    gArgs.ForceSetArg("-enablestakesplit", "1");
    gArgs.ForceSetArg("-minstakesplitvalue", "800");
    gArgs.ForceSetArg("-stakingefficiency", "98");

    CMutableTransaction coinstake = MakeCoinstake(10000 * COIN);
    CBlock block = MakeBlock();

    CAmount total_before = coinstake.vout[1].nValue;
    int64_t nReward = 100 * COIN; // Simulate reward portion

    bool fEnableStakeSplit = true;
    bool fEnableSideStaking = false;
    int64_t nMinStakeSplitValue = 800;
    double dEfficiency = 98.0;

    LOCK(cs_main);

    SplitCoinStakeOutput(coinstake, block, nReward, fEnableStakeSplit, fEnableSideStaking,
                         nMinStakeSplitValue, dEfficiency);

    // Should have split into multiple outputs
    BOOST_CHECK(coinstake.vout.size() > 2);

    // vout[0] must still be empty (coinstake marker)
    BOOST_CHECK(coinstake.vout[0].IsEmpty());

    // All outputs must sum to the original total
    CAmount total_after = 0;
    for (const auto& out : coinstake.vout) {
        total_after += out.nValue;
    }
    BOOST_CHECK_EQUAL(total_after, total_before);
}

// --------------------------------------------------------------------------
// Test 5: SplitCoinStakeOutput creates sidestake outputs.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(sidestake_outputs_placed)
{
    // Create a different key for the sidestake destination so it differs
    // from the coinstake address (otherwise the sidestake is skipped).
    CKey sidestakeKey;
    sidestakeKey.MakeNewKey(true);
    CTxDestination sidestakeDest = sidestakeKey.GetPubKey().GetID();

    GRC::LocalSideStake sidestake(
        sidestakeDest,
        GRC::Allocation(0.10), // 10%
        "test sidestake",
        GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE
    );
    GRC::GetSideStakeRegistry().NonContractAdd(sidestake, false);

    // The registry only hands out local sidestakes while -enablesidestaking
    // is on; the flag passed to SplitCoinStakeOutput below is not enough on
    // its own. This used to pass anyway because the previous case's teardown
    // forced -enablesidestaking to an empty string, which parses as true.
    gArgs.ForceSetArg("-enablesidestaking", "1");

    CMutableTransaction coinstake = MakeCoinstake(10000 * COIN);
    CBlock block = MakeBlock();

    int64_t nReward = 100 * COIN;
    bool fEnableStakeSplit = false;
    bool fEnableSideStaking = true;
    int64_t nMinStakeSplitValue = 800;
    double dEfficiency = 98.0;

    LOCK(cs_main);

    SplitCoinStakeOutput(coinstake, block, nReward, fEnableStakeSplit, fEnableSideStaking,
                         nMinStakeSplitValue, dEfficiency);

    // Should have at least 3 outputs: empty + coinstake + sidestake
    BOOST_CHECK(coinstake.vout.size() >= 3);

    // vout[0] must be empty
    BOOST_CHECK(coinstake.vout[0].IsEmpty());

    // Check that a sidestake output exists with approximately the right value
    CScript expectedScript;
    expectedScript.SetDestination(sidestakeDest);

    bool found_sidestake = false;
    CAmount expected_sidestake = (GRC::Allocation(0.10) * nReward).ToCAmount();
    for (size_t i = 1; i < coinstake.vout.size(); ++i) {
        if (coinstake.vout[i].scriptPubKey == expectedScript) {
            BOOST_CHECK_EQUAL(coinstake.vout[i].nValue, expected_sidestake);
            found_sidestake = true;
        }
    }
    BOOST_CHECK(found_sidestake);

    // All outputs must sum to original total
    CAmount total = 0;
    for (const auto& out : coinstake.vout) {
        total += out.nValue;
    }
    BOOST_CHECK_EQUAL(total, 10000 * COIN);
}

// --------------------------------------------------------------------------
// Test 5b: A voluntary sidestake back to the STAKING address must be suppressed,
// so the coinstake and sidestake outputs stay disjoint by address.
//
// The suppression used to compare scripts. That never matched in production: the sidestake
// script is built with SetDestination (P2PKH) while CreateCoinStake converts a TX_PUBKEYHASH
// kernel to P2PK, so a self-sidestake was emitted anyway. This test therefore builds the
// coinstake output as P2PK -- exactly what CreateCoinStake emits -- which is what makes it
// reproduce the bug; with the P2PKH coinstake used by the other cases here, the old script
// comparison would have matched and the test would pass either way.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(self_sidestake_to_staking_address_is_suppressed)
{
    // Sidestake configured to the SAME destination the coinstake pays.
    const CTxDestination coinstake_dest = key.GetPubKey().GetID();

    GRC::LocalSideStake sidestake(
        coinstake_dest,
        GRC::Allocation(0.10), // 10%
        "self sidestake",
        GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE
    );
    GRC::GetSideStakeRegistry().NonContractAdd(sidestake, false);

    // Build the coinstake with a P2PK output, as CreateCoinStake does.
    CMutableTransaction coinstake;
    coinstake.nVersion = 2;
    coinstake.nTime = pindex->nTime;
    coinstake.vin.resize(1);
    coinstake.vin[0].prevout = COutPoint(uint256(InsecureRandBytes(32)), 0);

    CTxOut empty;
    empty.SetEmpty();
    coinstake.vout.push_back(empty);

    CScript coinstake_script;
    coinstake_script << key.GetPubKey() << OP_CHECKSIG;
    coinstake.vout.push_back(CTxOut(10000 * COIN, coinstake_script));

    CBlock block = MakeBlock();

    int64_t nReward = 100 * COIN;
    bool fEnableStakeSplit = false;
    bool fEnableSideStaking = true;
    int64_t nMinStakeSplitValue = 800;
    double dEfficiency = 98.0;

    LOCK(cs_main);

    SplitCoinStakeOutput(coinstake, block, nReward, fEnableStakeSplit, fEnableSideStaking,
                         nMinStakeSplitValue, dEfficiency);

    // No output may pay the staking destination through the P2PKH sidestake script: the
    // allocation must have flowed back into the coinstake outputs instead.
    CScript sidestake_script;
    sidestake_script.SetDestination(coinstake_dest);

    for (size_t i = 1; i < coinstake.vout.size(); ++i) {
        BOOST_CHECK_MESSAGE(coinstake.vout[i].scriptPubKey != sidestake_script,
                            "a sidestake was emitted back to the staking address");
    }

    // Value is conserved either way.
    CAmount total = 0;
    for (const auto& out : coinstake.vout) {
        total += out.nValue;
    }
    BOOST_CHECK_EQUAL(total, 10000 * COIN);
}

// --------------------------------------------------------------------------
// Test 6: Full pipeline round-trip — reward, MRC, split, then serialize.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(full_pipeline_roundtrip)
{
    account.m_accrual = 72;

    gArgs.ForceSetArg("-enablestakesplit", "1");
    gArgs.ForceSetArg("-minstakesplitvalue", "800");
    gArgs.ForceSetArg("-stakingefficiency", "98");

    CMutableTransaction coinbase = MakeCoinbase();
    CMutableTransaction coinstake = MakeCoinstake(5000 * COIN);
    CBlock block = MakeBlock();
    block.vtx.resize(2);

    std::map<GRC::Cpid, std::pair<uint256, GRC::MRC>> mrc_map;
    std::map<GRC::Cpid, uint256> mrc_tx_map;

    LOCK2(cs_main, wallet->cs_wallet);

    // Step 1: CreateGridcoinReward
    int64_t nReward = 0;
    GRC::Claim claim;
    BOOST_CHECK(CreateGridcoinReward(coinbase, coinstake, block, pindex->pprev, nReward, claim));

    // Step 2: CreateMRCRewards
    BOOST_CHECK(CreateRestOfTheBlock(block, coinbase, coinstake, pindex->pprev, mrc_map, false));

    GRC::MRC mrc;
    CAmount mrc_reward{0}, mrc_fee{0};
    GRC::CreateMRC(pindex->pprev, mrc, mrc_reward, mrc_fee, wallet);
    mrc_map[cpid] = {uint256{}, mrc};

    uint32_t claim_contract_version = 2;
    CreateMRCRewards(coinbase, coinstake, block, mrc_map, mrc_tx_map,
                     nReward, claim_contract_version, claim, wallet);

    // Step 3: SplitCoinStakeOutput
    bool fEnableStakeSplit = true;
    bool fEnableSideStaking = false;
    int64_t nMinStakeSplitValue = 800;
    double dEfficiency = 98.0;
    SplitCoinStakeOutput(coinstake, block, nReward, fEnableStakeSplit, fEnableSideStaking,
                         nMinStakeSplitValue, dEfficiency);

    // Convert to CTransaction and verify round-trip
    CTransaction ctx(coinstake);
    uint256 hash_before = ctx.GetHash();

    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << ctx;
    CTransaction ctx2;
    ss >> ctx2;

    BOOST_CHECK(ctx2.GetHash() == hash_before);
    BOOST_CHECK(ctx2.IsCoinStake());

    // Also verify the coinbase round-trips with its claim contract
    CTransaction cb(coinbase);
    uint256 cb_hash = cb.GetHash();

    CDataStream ss2(SER_NETWORK, PROTOCOL_VERSION);
    ss2 << cb;
    CTransaction cb2;
    ss2 >> cb2;

    BOOST_CHECK(cb2.GetHash() == cb_hash);
}

// --------------------------------------------------------------------------
// Test 6b: A researcher whose wallet does not hold the beacon key stakes as a
// non-cruncher. The claim's dry run in CreateMRCRewards fails, and the
// research subsidy that CreateGridcoinReward added comes off the reward as
// well as off the coinstake output, so a 50% sidestake is sized from the
// block subsidy alone and the stake keeps its own value.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(failed_claim_dry_run_takes_the_subsidy_off_the_reward)
{
    CKey sidestake_key;
    sidestake_key.MakeNewKey(true);
    const CTxDestination sidestake_dest = sidestake_key.GetPubKey().GetID();

    GRC::LocalSideStake sidestake(
        sidestake_dest,
        GRC::Allocation(0.5), // 50%
        "test sidestake",
        GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE
    );
    GRC::GetSideStakeRegistry().NonContractAdd(sidestake, false);
    gArgs.ForceSetArg("-enablesidestaking", "1");

    // A wallet without the beacon key: the claim's dry run fails on the missing key.
    auto keyless = std::make_unique<CWallet>();

    account.m_accrual = 500 * COIN;

    CMutableTransaction coinbase = MakeCoinbase();
    CMutableTransaction coinstake = MakeCoinstake(10000 * COIN);
    CBlock block = MakeBlock();

    std::map<GRC::Cpid, std::pair<uint256, GRC::MRC>> mrc_map;
    std::map<GRC::Cpid, uint256> mrc_tx_map;
    uint32_t claim_contract_version = 2;

    LOCK(cs_main);

    int64_t nReward = 0;
    GRC::Claim claim;
    BOOST_REQUIRE(CreateGridcoinReward(coinbase, coinstake, block, pindex->pprev, nReward, claim));

    const CAmount cbr = claim.m_block_subsidy;
    const CAmount subsidy = claim.m_research_subsidy;
    BOOST_REQUIRE(subsidy > 0);
    BOOST_REQUIRE_EQUAL(nReward, cbr + subsidy);

    BOOST_REQUIRE(CreateMRCRewards(coinbase, coinstake, block, mrc_map, mrc_tx_map, nReward,
                                   claim_contract_version, claim, keyless.get()));

    // CreateMRCRewards moved the claim into the coinbase contract: read it back from there.
    const GRC::Claim out = coinbase.vContracts.back().CopyPayloadAs<GRC::Claim>();
    BOOST_REQUIRE(!out.m_mining_id.TryCpid());
    BOOST_CHECK_EQUAL(out.m_research_subsidy, 0);

    BOOST_CHECK_EQUAL(nReward, cbr);
    BOOST_CHECK_EQUAL(coinstake.vout[1].nValue, 10000 * COIN + cbr);

    const CScript stake_script = coinstake.vout[1].scriptPubKey;
    CScript sidestake_script;
    sidestake_script.SetDestination(sidestake_dest);

    bool split = false;
    bool side_on = true;
    int64_t min_split = 800;
    double eff = 98.0;
    SplitCoinStakeOutput(coinstake, block, nReward, split, side_on, min_split, eff);

    const CAmount side = (GRC::Allocation(0.5) * cbr).ToCAmount();

    BOOST_REQUIRE_EQUAL(CountOutputsTo(coinstake, sidestake_script), 1u);
    BOOST_CHECK_EQUAL(SumOutputsTo(coinstake, sidestake_script), side);

    const CAmount sum = SumOutputsTo(coinstake, stake_script);
    BOOST_CHECK_EQUAL(sum, 10000 * COIN + cbr - side);
    BOOST_CHECK(sum >= 10000 * COIN);
}

// --------------------------------------------------------------------------
// Test 6c: As Test 6b with a 100% sidestake, the final sidestake that
// SplitCoinStakeOutput sizes from the stake's input value: it is paid the
// block subsidy, and the stake keeps exactly its input.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(failed_claim_dry_run_full_sidestake_pays_only_the_reward)
{
    CKey sidestake_key;
    sidestake_key.MakeNewKey(true);
    const CTxDestination sidestake_dest = sidestake_key.GetPubKey().GetID();

    GRC::LocalSideStake sidestake(
        sidestake_dest,
        GRC::Allocation(1), // 100%
        "test sidestake",
        GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE
    );
    GRC::GetSideStakeRegistry().NonContractAdd(sidestake, false);
    gArgs.ForceSetArg("-enablesidestaking", "1");

    // A wallet without the beacon key: the claim's dry run fails on the missing key.
    auto keyless = std::make_unique<CWallet>();

    account.m_accrual = 500 * COIN;

    CMutableTransaction coinbase = MakeCoinbase();
    CMutableTransaction coinstake = MakeCoinstake(10000 * COIN);
    CBlock block = MakeBlock();

    std::map<GRC::Cpid, std::pair<uint256, GRC::MRC>> mrc_map;
    std::map<GRC::Cpid, uint256> mrc_tx_map;
    uint32_t claim_contract_version = 2;

    LOCK(cs_main);

    int64_t nReward = 0;
    GRC::Claim claim;
    BOOST_REQUIRE(CreateGridcoinReward(coinbase, coinstake, block, pindex->pprev, nReward, claim));

    const CAmount cbr = claim.m_block_subsidy;
    const CAmount subsidy = claim.m_research_subsidy;
    BOOST_REQUIRE(subsidy > 0);
    BOOST_REQUIRE_EQUAL(nReward, cbr + subsidy);

    BOOST_REQUIRE(CreateMRCRewards(coinbase, coinstake, block, mrc_map, mrc_tx_map, nReward,
                                   claim_contract_version, claim, keyless.get()));

    // CreateMRCRewards moved the claim into the coinbase contract: read it back from there.
    const GRC::Claim out = coinbase.vContracts.back().CopyPayloadAs<GRC::Claim>();
    BOOST_REQUIRE(!out.m_mining_id.TryCpid());
    BOOST_CHECK_EQUAL(out.m_research_subsidy, 0);

    BOOST_CHECK_EQUAL(nReward, cbr);
    BOOST_CHECK_EQUAL(coinstake.vout[1].nValue, 10000 * COIN + cbr);

    const CScript stake_script = coinstake.vout[1].scriptPubKey;
    CScript sidestake_script;
    sidestake_script.SetDestination(sidestake_dest);

    bool split = false;
    bool side_on = true;
    int64_t min_split = 800;
    double eff = 98.0;
    SplitCoinStakeOutput(coinstake, block, nReward, split, side_on, min_split, eff);

    BOOST_REQUIRE_EQUAL(CountOutputsTo(coinstake, sidestake_script), 1u);
    BOOST_CHECK_EQUAL(SumOutputsTo(coinstake, sidestake_script), cbr);
    BOOST_CHECK_EQUAL(SumOutputsTo(coinstake, stake_script), 10000 * COIN);
}

// --------------------------------------------------------------------------
// Test 6d: As Test 6b with a protocol mandatory sidestake (block version 13)
// in place of the local one: the mandatory output is sized from the reward
// too, and with the subsidy off the reward it is paid its share of the
// block subsidy only.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(failed_claim_dry_run_mandatory_sidestake_pays_only_the_reward)
{
    // Clears the mandatory sidestake entries and the sidestake database on entry and on exit, not the local entries.
    grc_test::RegistryReset sidestake_reset({GRC::ContractType::SIDESTAKE});

    CKey mandatory_key;
    mandatory_key.MakeNewKey(true);
    const CTxDestination mandatory_dest = mandatory_key.GetPubKey().GetID();

    CommitSideStake(mandatory_dest, GRC::Allocation(1, 20), pindex->nHeight + 1);

    // A wallet without the beacon key: the claim's dry run fails on the missing key.
    auto keyless = std::make_unique<CWallet>();

    account.m_accrual = 500 * COIN;

    CMutableTransaction coinbase = MakeCoinbase();
    CMutableTransaction coinstake = MakeCoinstake(10000 * COIN);
    CBlock block = MakeBlock();
    block.nVersion = 13;

    std::map<GRC::Cpid, std::pair<uint256, GRC::MRC>> mrc_map;
    std::map<GRC::Cpid, uint256> mrc_tx_map;
    uint32_t claim_contract_version = 2;

    LOCK(cs_main);

    int64_t nReward = 0;
    GRC::Claim claim;
    BOOST_REQUIRE(CreateGridcoinReward(coinbase, coinstake, block, pindex->pprev, nReward, claim));

    const CAmount cbr = claim.m_block_subsidy;
    const CAmount subsidy = claim.m_research_subsidy;
    BOOST_REQUIRE(subsidy > 0);
    BOOST_REQUIRE_EQUAL(nReward, cbr + subsidy);

    BOOST_REQUIRE(CreateMRCRewards(coinbase, coinstake, block, mrc_map, mrc_tx_map, nReward,
                                   claim_contract_version, claim, keyless.get()));

    // CreateMRCRewards moved the claim into the coinbase contract: read it back from there.
    const GRC::Claim out = coinbase.vContracts.back().CopyPayloadAs<GRC::Claim>();
    BOOST_REQUIRE(!out.m_mining_id.TryCpid());
    BOOST_CHECK_EQUAL(out.m_research_subsidy, 0);

    BOOST_CHECK_EQUAL(nReward, cbr);
    BOOST_CHECK_EQUAL(coinstake.vout[1].nValue, 10000 * COIN + cbr);

    const CScript stake_script = coinstake.vout[1].scriptPubKey;
    CScript mandatory_script;
    mandatory_script.SetDestination(mandatory_dest);

    // The miner's own test for sidestaking: a mandatory entry turns it on whatever -enablesidestaking says.
    bool split = false;
    bool side_on = !GRC::GetSideStakeRegistry().ActiveSideStakeEntries(GRC::SideStake::FilterFlag::ALL, false).empty();
    BOOST_REQUIRE(side_on);
    int64_t min_split = 800;
    double eff = 98.0;
    SplitCoinStakeOutput(coinstake, block, nReward, split, side_on, min_split, eff);

    const CAmount mand = (GRC::Allocation(1, 20) * cbr).ToCAmount();

    BOOST_REQUIRE_EQUAL(CountOutputsTo(coinstake, mandatory_script), 1u);
    BOOST_CHECK_EQUAL(SumOutputsTo(coinstake, mandatory_script), mand);
    BOOST_CHECK_EQUAL(SumOutputsTo(coinstake, stake_script), 10000 * COIN + cbr - mand);
}

// --------------------------------------------------------------------------
// Test 6e: As Test 6b, with an MRC paid in the same block. CreateMRCRewards
// adds the staker's share of the MRC fee to the reward and to the coinstake
// output before the claim's dry run fails, and the failure branch takes only
// the research subsidy off both, so that share stays in each: a 50% sidestake
// is paid half of the block subsidy plus the share, and the stake keeps its
// own value.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(failed_claim_dry_run_keeps_the_mrc_staker_fees)
{
    CKey sidestake_key;
    sidestake_key.MakeNewKey(true);
    const CTxDestination sidestake_dest = sidestake_key.GetPubKey().GetID();

    GRC::LocalSideStake sidestake(
        sidestake_dest,
        GRC::Allocation(0.5), // 50%
        "test sidestake",
        GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE
    );
    GRC::GetSideStakeRegistry().NonContractAdd(sidestake, false);
    gArgs.ForceSetArg("-enablesidestaking", "1");

    // A wallet without the beacon key: the claim's dry run fails on the missing key.
    auto keyless = std::make_unique<CWallet>();

    account.m_accrual = 500 * COIN;

    CMutableTransaction coinbase = MakeCoinbase();
    CMutableTransaction coinstake = MakeCoinstake(10000 * COIN);
    CBlock block = MakeBlock();

    std::map<GRC::Cpid, std::pair<uint256, GRC::MRC>> mrc_map;
    std::map<GRC::Cpid, uint256> mrc_tx_map;
    uint32_t claim_contract_version = 2;

    LOCK(cs_main);

    int64_t nReward = 0;
    GRC::Claim claim;
    BOOST_REQUIRE(CreateGridcoinReward(coinbase, coinstake, block, pindex->pprev, nReward, claim));

    const CAmount cbr = claim.m_block_subsidy;
    const CAmount subsidy = claim.m_research_subsidy;
    BOOST_REQUIRE(subsidy > 0);
    BOOST_REQUIRE_EQUAL(nReward, cbr + subsidy);

    // One MRC in the block, built as full_pipeline_roundtrip builds it. The
    // fixture's wallet holds the beacon key and signs the MRC; only the
    // staker's wallet lacks the key.
    BOOST_REQUIRE(CreateRestOfTheBlock(block, coinbase, coinstake, pindex->pprev, mrc_map, false));

    GRC::MRC mrc;
    CAmount mrc_reward{0}, mrc_fee{0};
    GRC::CreateMRC(pindex->pprev, mrc, mrc_reward, mrc_fee, wallet);
    mrc_map[cpid] = {uint256{}, mrc};

    // The fee split as CreateMRCRewards makes it: the foundation's share, the
    // staker's share (the rest of the fee), and what the MRC output pays.
    const Fraction foundation = FoundationSideStakeAllocation();
    const CAmount foundation_fee = mrc.m_fee * foundation.GetNumerator() / foundation.GetDenominator();
    const CAmount staker_fee = mrc.m_fee - foundation_fee;
    const CAmount mrc_paid = mrc.m_research_subsidy - mrc.m_fee;
    BOOST_REQUIRE(foundation_fee > 0);
    BOOST_REQUIRE(staker_fee > 0);
    BOOST_REQUIRE(mrc_paid > 0);

    BOOST_REQUIRE(CreateMRCRewards(coinbase, coinstake, block, mrc_map, mrc_tx_map, nReward,
                                   claim_contract_version, claim, keyless.get()));

    // CreateMRCRewards moved the claim into the coinbase contract: read it back from there.
    const GRC::Claim out = coinbase.vContracts.back().CopyPayloadAs<GRC::Claim>();
    BOOST_REQUIRE(!out.m_mining_id.TryCpid());
    BOOST_CHECK_EQUAL(out.m_research_subsidy, 0);
    BOOST_CHECK_EQUAL(out.m_mrc_tx_map.size(), 1u);

    // The MRC was paid: the foundation's share and the MRC output follow the
    // stake output. The MRC pays the beacon's address, which is the fixture
    // key's, so it shares the stake's script.
    BOOST_REQUIRE_EQUAL(coinstake.vout.size(), 4u);
    BOOST_CHECK_EQUAL(coinstake.vout[2].nValue, foundation_fee);
    BOOST_CHECK_EQUAL(coinstake.vout[3].nValue, mrc_paid);
    BOOST_REQUIRE(coinstake.vout[3].scriptPubKey == coinstake.vout[1].scriptPubKey);

    BOOST_CHECK_EQUAL(nReward, cbr + staker_fee);
    BOOST_CHECK_EQUAL(coinstake.vout[1].nValue, 10000 * COIN + cbr + staker_fee);

    const CScript stake_script = coinstake.vout[1].scriptPubKey;
    CScript sidestake_script;
    sidestake_script.SetDestination(sidestake_dest);

    bool split = false;
    bool side_on = true;
    int64_t min_split = 800;
    double eff = 98.0;
    SplitCoinStakeOutput(coinstake, block, nReward, split, side_on, min_split, eff);

    const CAmount side = (GRC::Allocation(0.5) * (cbr + staker_fee)).ToCAmount();

    BOOST_REQUIRE_EQUAL(CountOutputsTo(coinstake, sidestake_script), 1u);
    BOOST_CHECK_EQUAL(SumOutputsTo(coinstake, sidestake_script), side);

    // The stake's own outputs: everything paid to its script but the MRC output.
    const CAmount sum = SumOutputsTo(coinstake, stake_script) - mrc_paid;
    BOOST_CHECK_EQUAL(sum, 10000 * COIN + cbr + staker_fee - side);
    BOOST_CHECK(sum >= 10000 * COIN);
}

// --------------------------------------------------------------------------
// Test 7: Claim contract survives coinbase conversion and round-trip.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(coinbase_claim_contract_preserved)
{
    // Build a claim with identifiable fields
    GRC::Claim claim;
    claim.m_mining_id = GRC::MiningId::ForNoncruncher();
    claim.m_block_subsidy = 10 * COIN;
    claim.m_client_version = "test_version";
    claim.m_organization = "test_org";

    // Build a coinbase with the claim contract
    CMutableTransaction coinbase = MakeCoinbase();
    coinbase.vContracts.emplace_back(GRC::MakeContract<GRC::Claim>(
        2, // claim contract version
        GRC::ContractAction::ADD,
        std::move(claim)));

    BOOST_CHECK_EQUAL(coinbase.vContracts.size(), 1u);
    BOOST_CHECK(coinbase.vContracts[0].m_type == GRC::ContractType::CLAIM);

    // Convert to CTransaction
    CTransaction ctx(coinbase);
    BOOST_CHECK_EQUAL(ctx.vContracts.size(), 1u);
    BOOST_CHECK(ctx.vContracts[0].m_type == GRC::ContractType::CLAIM);

    // Serialize → deserialize
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << ctx;
    CTransaction ctx2;
    ss >> ctx2;

    BOOST_CHECK(ctx2.GetHash() == ctx.GetHash());
    BOOST_CHECK_EQUAL(ctx2.vContracts.size(), 1u);
    BOOST_CHECK(ctx2.vContracts[0].m_type == GRC::ContractType::CLAIM);
    BOOST_CHECK(ctx2.vContracts[0].m_action == GRC::ContractAction::ADD);
}

// --------------------------------------------------------------------------
// Test: a remainder rule receives exactly what would have stayed home.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(sidestake_remainder_takes_what_stays_home)
{
    CKey k_explicit, k_remainder;
    k_explicit.MakeNewKey(true);
    k_remainder.MakeNewKey(true);
    const CTxDestination explicit_dest = k_explicit.GetPubKey().GetID();
    const CTxDestination remainder_dest = k_remainder.GetPubKey().GetID();

    GRC::GetSideStakeRegistry().NonContractAdd(
        GRC::LocalSideStake(explicit_dest, GRC::Allocation(0.25), "explicit",
                            GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE), false);
    GRC::GetSideStakeRegistry().NonContractAdd(
        GRC::LocalSideStake(remainder_dest, GRC::Allocation(0.0), "the rest",
                            GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE,
                            /*start_time=*/0, /*end_time=*/0, /*is_remainder=*/true), false);

    gArgs.ForceSetArg("-enablesidestaking", "1");

    int64_t nReward = 100 * COIN;

    // SplitCoinStakeOutput re-partitions the EXISTING coinstake value; in
    // production CreateGridcoinReward has already added the reward to vout[1]
    // when the split runs. Mirror that state here.
    CMutableTransaction coinstake = MakeCoinstake(10000 * COIN + nReward);
    CBlock block = MakeBlock();

    LOCK(cs_main);
    bool fEnableStakeSplit = false;
    bool fEnableSideStaking = true;
    int64_t nMinStakeSplitValue = 800;
    double dEfficiency = 98.0;
    SplitCoinStakeOutput(coinstake, block, nReward, fEnableStakeSplit, fEnableSideStaking,
                         nMinStakeSplitValue, dEfficiency);

    const CAmount explicit_expected = (GRC::Allocation(0.25) * nReward).ToCAmount();

    CScript explicit_script, remainder_script;
    explicit_script.SetDestination(explicit_dest);
    remainder_script.SetDestination(remainder_dest);

    int explicit_hits = 0;
    int remainder_hits = 0;
    CAmount total = 0;

    for (const CTxOut& out : coinstake.vout) {
        total += out.nValue;
        if (out.scriptPubKey == explicit_script) {
            BOOST_CHECK_EQUAL(out.nValue, explicit_expected);
            ++explicit_hits;
        }
        if (out.scriptPubKey == remainder_script) {
            BOOST_CHECK_EQUAL(out.nValue, nReward - explicit_expected);
            ++remainder_hits;
        }
    }

    BOOST_CHECK_EQUAL(explicit_hits, 1);
    BOOST_CHECK_EQUAL(remainder_hits, 1);   // deterministic, not shuffle-excluded
    BOOST_CHECK_EQUAL(total, 10000 * COIN + nReward); // value conserved exactly
}

// --------------------------------------------------------------------------
// Test: out-of-window rules allocate nothing, and when a remainder rule exists
// their shares flow to it instead of home.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(sidestake_date_window_gates_allocation)
{
    const int64_t t0 = pindex->nTime; // MakeBlock stamps the block with this time

    CKey k_old, k_future, k_live, k_remainder;
    k_old.MakeNewKey(true);
    k_future.MakeNewKey(true);
    k_live.MakeNewKey(true);
    k_remainder.MakeNewKey(true);
    const CTxDestination old_dest = k_old.GetPubKey().GetID();
    const CTxDestination future_dest = k_future.GetPubKey().GetID();
    const CTxDestination live_dest = k_live.GetPubKey().GetID();
    const CTxDestination remainder_dest = k_remainder.GetPubKey().GetID();

    GRC::GetSideStakeRegistry().NonContractAdd(
        GRC::LocalSideStake(old_dest, GRC::Allocation(0.25), "expired",
                            GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE,
                            t0 - 2000, t0 - 1000, false), false);
    GRC::LocalSideStake future_rule(future_dest, GRC::Allocation(0.25), "not yet",
                                    GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE,
                                    t0 + 1000, t0 + 2000, false);
    BOOST_CHECK(!future_rule.ActiveAt(t0));
    GRC::GetSideStakeRegistry().NonContractAdd(future_rule, false);
    GRC::GetSideStakeRegistry().NonContractAdd(
        GRC::LocalSideStake(live_dest, GRC::Allocation(0.20), "live",
                            GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE,
                            t0, t0, false), false); // inclusive both ends
    gArgs.ForceSetArg("-enablesidestaking", "1");

    int64_t nReward = 100 * COIN;

    // Without a remainder rule, skipped shares simply stay home.
    {
        CMutableTransaction coinstake = MakeCoinstake(10000 * COIN + nReward);
        CBlock block = MakeBlock();
        LOCK(cs_main);
        bool fEnableStakeSplit = false;
        bool fEnableSideStaking = true;
        int64_t nMinStakeSplitValue = 800;
        double dEfficiency = 98.0;
        SplitCoinStakeOutput(coinstake, block, nReward, fEnableStakeSplit, fEnableSideStaking,
                             nMinStakeSplitValue, dEfficiency);

        CScript old_script, future_script, live_script;
        old_script.SetDestination(old_dest);
        future_script.SetDestination(future_dest);
        live_script.SetDestination(live_dest);

        int live_hits = 0;
        for (const CTxOut& out : coinstake.vout) {
            BOOST_CHECK(out.scriptPubKey != old_script);
            BOOST_CHECK(out.scriptPubKey != future_script);
            if (out.scriptPubKey == live_script) {
                BOOST_CHECK_EQUAL(out.nValue, (GRC::Allocation(0.20) * nReward).ToCAmount());
                ++live_hits;
            }
        }
        BOOST_CHECK_EQUAL(live_hits, 1);
    }

    // With a remainder rule, the expired and not-yet-started shares flow to it.
    GRC::GetSideStakeRegistry().NonContractAdd(
        GRC::LocalSideStake(remainder_dest, GRC::Allocation(0.0), "the rest",
                            GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE,
                            0, 0, true), false);
    {
        CMutableTransaction coinstake = MakeCoinstake(10000 * COIN + nReward);
        CBlock block = MakeBlock();
        LOCK(cs_main);
        bool fEnableStakeSplit = false;
        bool fEnableSideStaking = true;
        int64_t nMinStakeSplitValue = 800;
        double dEfficiency = 98.0;
        SplitCoinStakeOutput(coinstake, block, nReward, fEnableStakeSplit, fEnableSideStaking,
                             nMinStakeSplitValue, dEfficiency);

        CScript old_script, future_script, remainder_script;
        old_script.SetDestination(old_dest);
        future_script.SetDestination(future_dest);
        remainder_script.SetDestination(remainder_dest);

        CAmount remainder_value = 0;
        CAmount total = 0;
        for (const CTxOut& out : coinstake.vout) {
            total += out.nValue;
            BOOST_CHECK(out.scriptPubKey != old_script);
            BOOST_CHECK(out.scriptPubKey != future_script);
            if (out.scriptPubKey == remainder_script) {
                remainder_value += out.nValue;
            }
        }

        const CAmount live_expected = (GRC::Allocation(0.20) * nReward).ToCAmount();
        BOOST_CHECK_EQUAL(remainder_value, nReward - live_expected);
        BOOST_CHECK_EQUAL(total, 10000 * COIN + nReward);
    }
}

// --------------------------------------------------------------------------
// Test: a rule paying the staking wallet's own address stays home, counts as
// allocated, and the remainder is computed net of it.
// --------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(sidestake_own_address_counts_and_nets)
{
    // MakeCoinstake pays vout[1] to the fixture key, so that address IS the
    // coinstake destination for the split.
    const CTxDestination own_dest = key.GetPubKey().GetID();

    CKey k_other, k_remainder;
    k_other.MakeNewKey(true);
    k_remainder.MakeNewKey(true);
    const CTxDestination other_dest = k_other.GetPubKey().GetID();
    const CTxDestination remainder_dest = k_remainder.GetPubKey().GetID();

    GRC::GetSideStakeRegistry().NonContractAdd(
        GRC::LocalSideStake(own_dest, GRC::Allocation(0.30), "home",
                            GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE), false);
    GRC::GetSideStakeRegistry().NonContractAdd(
        GRC::LocalSideStake(other_dest, GRC::Allocation(0.20), "other",
                            GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE), false);
    GRC::GetSideStakeRegistry().NonContractAdd(
        GRC::LocalSideStake(remainder_dest, GRC::Allocation(0.0), "the rest",
                            GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE,
                            0, 0, true), false);

    gArgs.ForceSetArg("-enablesidestaking", "1");

    int64_t nReward = 100 * COIN;
    CMutableTransaction coinstake = MakeCoinstake(10000 * COIN + nReward);
    CBlock block = MakeBlock();

    LOCK(cs_main);
    bool fEnableStakeSplit = false;
    bool fEnableSideStaking = true;
    int64_t nMinStakeSplitValue = 800;
    double dEfficiency = 98.0;
    SplitCoinStakeOutput(coinstake, block, nReward, fEnableStakeSplit, fEnableSideStaking,
                         nMinStakeSplitValue, dEfficiency);

    const CAmount other_expected = (GRC::Allocation(0.20) * nReward).ToCAmount();
    const CAmount own_expected = (GRC::Allocation(0.30) * nReward).ToCAmount();

    CScript own_script, other_script, remainder_script;
    own_script.SetDestination(own_dest);
    other_script.SetDestination(other_dest);
    remainder_script.SetDestination(remainder_dest);

    CAmount remainder_value = -1;
    CAmount total = 0;
    std::vector<CAmount> own_outputs;
    for (const CTxOut& out : coinstake.vout) {
        total += out.nValue;
        if (out.scriptPubKey == remainder_script) {
            BOOST_CHECK_EQUAL(remainder_value, -1); // exactly one remainder output
            remainder_value = out.nValue;
        } else if (out.scriptPubKey == other_script) {
            BOOST_CHECK_EQUAL(out.nValue, other_expected);
        } else if (out.scriptPubKey == own_script) {
            // The home stake output carries the same P2PKH script as the own-address
            // rule's destination, so the script cannot separate them — only the value
            // can. There must be exactly one output on this script and it must be the
            // home output, not a 30-coin sidestake output.
            own_outputs.push_back(out.nValue);
        }
    }

    // Its share arrives on the home output — principal + 30 (own share) — while the
    // remainder took the other 50 of the reward.
    BOOST_REQUIRE_EQUAL(own_outputs.size(), 1u);
    BOOST_CHECK_EQUAL(own_outputs[0], 10000 * COIN + own_expected);

    BOOST_CHECK_EQUAL(remainder_value, nReward - other_expected - own_expected);
    BOOST_CHECK_EQUAL(total, 10000 * COIN + nReward);
}

BOOST_AUTO_TEST_SUITE_END()
