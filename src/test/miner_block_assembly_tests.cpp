// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

//!
//! Block assembly: the mempool selection loop in CreateRestOfTheBlock.
//!
//! Until issue #3290 these lines had no unit coverage at all. The two existing
//! drivers of CreateRestOfTheBlock -- coinstake_construction_tests.cpp and
//! gridcoin/mrc_tests.cpp -- run against a MOCK chain with an EMPTY mempool, so
//! the loop body never executes a single iteration; they cover the prologue and
//! the epilogue around it. Everything about which transactions reach a block was
//! therefore reachable only from test/functional/, where observing it costs a
//! real staked block.
//!
//! What makes this testable is RegtestChainSetup (test/chain_setup.h): a real
//! regtest chain with the genesis premine spendable. Note that the assertions
//! here never mine -- they populate the mempool and call CreateRestOfTheBlock
//! directly -- so none of them inherits the regtest stake lottery that put
//! mining_fee_policy.py in EXTENDED_SCRIPTS.
//!
//! FEE RULE FOR EVERY CANDIDATE HERE. Any transaction that is meant to be
//! evaluated past the size guard is funded at >= 100 satoshi per serialized
//! byte. The miner applies two floors: the ABSOLUTE GetMinFee floor (nBytes = 0
//! is size-independent, a flat 100,000) and, since #3291, a fee-RATE floor
//! defaulting to the same 100,000 per KILOBYTE. The two coincide at exactly
//! 1000 bytes and diverge above it, and AddToMempool uses addUnchecked, which
//! bypasses the size-scaled relay floor that makes the rate floor inert for
//! real traffic. Funding by rate keeps every candidate above both floors.
//!

#include "amount.h"
#include "chain.h"
#include "chainparams.h"
#include "consensus/consensus.h"
#include "consensus/tx_verify.h"
#include "gridcoin/beacon.h"
#include "gridcoin/claim.h"
#include "gridcoin/contract/contract.h"
#include "gridcoin/cpid.h"
#include "gridcoin/pool.h"
#include "gridcoin/mrc.h"
#include "gridcoin/staking/difficulty.h"
#include "gridcoin/staking/kernel.h"
#include "gridcoin/staking/status.h"
#include "init.h"
#include "miner.h"
#include "node/blockstorage.h"
#include "node/chainman.h"
#include "policy/fees.h"
#include "primitives/block.h"
#include "primitives/transaction.h"
#include "scheduler.h"
#include "script/interpreter.h"
#include "script/script.h"
#include "script/sign.h"
#include "support/allocators/secure.h"
#include "gridcoin/tx_message.h"
#include "gridcoin/voting/payloads.h"
#include "gridcoin/voting/vote.h"
#include "test/chain_setup.h"
#include "test/sigsection_test_helpers.h"
#include "test/state_guard.h"
#include "txmempool.h"
#include "validation.h"
#include "validationinterface.h"
#include "wallet/wallet.h"

#include <boost/signals2/connection.hpp>
#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <vector>

using grc_test::AddToMempool;
using grc_test::CreateAndProcessBlock;
using grc_test::CreateSpend;
using grc_test::MakeBlockAndCoinstake;
using grc_test::PremineCoinbase;
using grc_test::SpendablePremineOutputs;

namespace {

using MrcMap = std::map<GRC::Cpid, std::pair<uint256, GRC::MRC>>;

//! Serialized size the miner measures a candidate by.
unsigned int TxSize(const CTransaction& tx)
{
    return ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION);
}

//! The fee rate the miner ranks a transaction paying `fee` by.
FeeRate Rate(const CTransaction& tx, CAmount fee)
{
    return FeeRate{fee, TxSize(tx)};
}

//! Fund a candidate at `sat_per_byte`, which is how every case here stays above
//! both the absolute floor on this branch and the fee-rate floor #3291 adds.
CAmount FeeAtRate(const CTransaction& probe, CAmount sat_per_byte)
{
    return (CAmount)TxSize(probe) * sat_per_byte;
}

//! Build a spend with `build(fee)` and fund it at `sat_per_byte` of its own
//! serialized size.
//!
//! The fee is part of what is signed, and at some fees the signature is a byte
//! shorter, so a size measured at one fee need not hold at another. The fee is
//! worked out from the size at a placeholder fee, and if the spend at that fee
//! is another size, once more from that size. If the spend at the second fee is
//! a third size again, it is kept anyway, a byte's worth off `sat_per_byte`:
//! under 1% for every shape here, and every case asserts the rate relations it
//! depends on against the transactions it built.
CTransaction BuildAtRate(const std::function<CTransaction(CAmount)>& build, CAmount sat_per_byte,
                         CAmount& fee_out)
{
    const CTransaction probe = build(COIN);
    fee_out = FeeAtRate(probe, sat_per_byte);

    const CTransaction tx = build(fee_out);

    if (TxSize(tx) == TxSize(probe)) return tx;

    BOOST_TEST_MESSAGE("a spend is " << TxSize(tx) << " bytes at the fee worked out from "
                       << TxSize(probe) << " bytes; working the fee out again");

    fee_out = FeeAtRate(tx, sat_per_byte);

    const CTransaction second = build(fee_out);

    if (TxSize(second) != TxSize(tx)) {
        BOOST_TEST_MESSAGE("a spend is " << TxSize(second) << " bytes at the fee worked out from "
                           << TxSize(tx) << " bytes; keeping it");
    }

    return second;
}

//! Build one candidate spending premine output `index`, sized by `n_outputs`
//! and funded at `sat_per_byte`. The fee is derived from the transaction's real
//! serialized size rather than an estimate (see BuildAtRate).
CTransaction MakeCandidate(size_t index, int n_outputs, CAmount sat_per_byte, CAmount& fee_out)
{
    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_MESSAGE(index < coins.size(), "not enough spendable premine outputs");

    const CTransaction tx = BuildAtRate([&](CAmount fee) {
        return CreateSpend(PremineCoinbase(), coins[index].n, fee, n_outputs);
    }, sat_per_byte, fee_out);

    // The rate floor is not the only one. The miner also compares the ABSOLUTE
    // fee against GetMinFee(tx, nBlockSize, GMF_BLOCK), which passes nBytes = 0
    // and is therefore a flat MIN_TX_FEE * 10 regardless of size, and
    // ConnectInputs applies the same flat floor a second time. A candidate that
    // misses it is skipped (the selection loop continues past it since #3291),
    // so a case that funds too thinly would surface as a confusing assertion
    // on the block's contents; fail it here as bad setup instead.
    BOOST_REQUIRE_MESSAGE(fee_out >= GetMinFee(tx),
        "candidate underfunded for the miner's absolute floor: a small transaction "
        "needs roughly 520 satoshi per byte to clear a flat 100000");

    return tx;
}

//! As MakeCandidate, but every output carries `script`. Used to reach the sigop
//! guard, which counts signature operations in the output scripts.
CTransaction MakeCandidateToScript(size_t index, const CScript& script, int n_outputs,
                                   CAmount sat_per_byte, CAmount& fee_out)
{
    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_MESSAGE(index < coins.size(), "not enough spendable premine outputs");

    return BuildAtRate([&](CAmount fee) {
        return grc_test::CreateSpendToScript(PremineCoinbase(), coins[index].n, fee, script, n_outputs);
    }, sat_per_byte, fee_out);
}

//! Run block assembly over whatever is in the mempool, returning the selected
//! transactions in selection order. block.vtx is filled by push_back after the
//! coinbase/coinstake pair, so vtx[2:] IS the order the loop chose.
std::vector<CTransaction> AssembleBlock(CAmount& fees_out)
{
    CBlock block;
    CMutableTransaction coinbase;
    CMutableTransaction coinstake;
    MakeBlockAndCoinstake(block, coinbase, coinstake);

    MrcMap mrc_map;

    {
        LOCK(cs_main);
        BOOST_REQUIRE(pindexBest != nullptr);
        BOOST_REQUIRE(CreateRestOfTheBlock(block, coinbase, coinstake, pindexBest, mrc_map, false));
    }

    // The epilogue parks the accumulated fees on the coinbase's only output.
    fees_out = coinbase.vout[0].nValue;

    BOOST_REQUIRE(block.vtx.size() >= 2);

    return std::vector<CTransaction>(block.vtx.begin() + 2, block.vtx.end());
}

bool Contains(const std::vector<CTransaction>& txs, const CTransaction& tx)
{
    const uint256 hash = tx.GetHash();

    for (const CTransaction& candidate : txs) {
        if (candidate.GetHash() == hash) return true;
    }

    return false;
}

// StateGuard does not capture the -mintxfee global, so put it back however
// the case exits.
struct MinTxFeeRestorer {
    CAmount m_saved{nMinerMinTxFee};
    ~MinTxFeeRestorer() { nMinerMinTxFee = m_saved; }
};

// GetBaseFee's x10 for nVersion >= 2, plus 2%
constexpr CAmount FLAT_FLOOR_WITH_MARGIN = MIN_TX_FEE * 10 * 102 / 100;

//! A size and a raised -mintxfee at which a fee of exactly floor * size / 1000
//! is a whole number of satoshi.
struct ExactFloor {
    int n_outputs;
    unsigned int size;
    CAmount floor;
    CAmount fee;
};

//! Search for an ExactFloor. `build(fee, n_outputs)` makes the transaction to
//! measure; it is called once with a placeholder fee to size a shape and once
//! more to rebuild it at the found fee.
//!
//! A floor F gives a whole-satoshi fee at size s only when F is a multiple of
//! `step`. A shape is skipped when that step is a multiple of 500, and so is a
//! floor that is (see control 2 in the first case below). A rebuild whose size
//! differs from the probe's moves on to the next shape. The search starts at
//! FLAT_FLOOR_WITH_MARGIN, the miner's flat absolute floor plus 2%, so every
//! fee it can return also clears that floor even if a signature is a byte or
//! two shorter. Nothing here is floating point, so the search finds the same
//! shape and floor on every platform.
std::optional<ExactFloor> FindExactFloor(
    const std::function<CTransaction(CAmount, int)>& build)
{
    for (int n = 1; n <= 40; ++n) {
        const CTransaction probe = build(COIN, n);
        const unsigned int s = TxSize(probe);
        const CAmount step = 1000 / std::gcd((CAmount)s, CAmount{1000});

        if (step % 500 == 0) continue;

        CAmount start = (FLAT_FLOOR_WITH_MARGIN * 1000 + s - 1) / s;
        start = (start + step - 1) / step * step;

        const CAmount floor = start % 500 == 0 ? start + step : start;
        const CTransaction rebuilt = build(floor * s / 1000, n);

        if (TxSize(rebuilt) != s) continue;

        return ExactFloor{n, s, floor, floor * s / 1000};
    }

    return std::nullopt;
}

} // anonymous namespace

// RegistryResetFor is here because the POOL cases below seed the process-global
// PoolRegistry. StateGuard deliberately does NOT restore registries (state_guard.h
// -- Reset() is destructive and some suites want it on entry only), so the reset
// has to be asked for. Those cases modify an existing builtin seed rather than
// adding an entry; the suite-level leak detector compares each registry's
// current entries one by one, not just the count, so it names the edited entry
// if this reset is ever dropped. The reset is declared before RegtestChainSetup
// so that it runs after the chain rewind's contract reverts, as in
// pool_chain_tests.
//
// WalletTxScope is the per-case fixture: the chain is shared, but every
// unconfirmed entry a case adds is erased at its exit, so no case hands a
// sibling a resend candidate and the cases hold in any order (--random
// shuffles them). It does not restore entries a case REMOVES -- the resend
// case's forced ResendWalletTransactions can erase pre-existing invalid
// entries -- so this is a no-leak guarantee for what cases add, not a
// restoration of the whole entry set (see chain_setup.h).
BOOST_FIXTURE_TEST_SUITE(miner_block_assembly_tests, grc_test::WalletTxScope, *boost::unit_test::fixture<grc_test::RegistryResetFor<GRC::ContractType::POOL_REGISTER>>() *boost::unit_test::fixture<grc_test::RegtestChainSetup>())

//!
//! The fixture's own precondition: a real chain, and premine coins that the
//! transaction index can resolve. Everything below is meaningless without it,
//! so it is asserted separately rather than left implicit in a failure
//! elsewhere.
//!
//! Asserted as the invariant that holds for the fixture's whole lifetime, not
//! as the state at suite entry: the cases run in any order, and the cases that
//! mine put the chain back when they end (TipRestorer). The fixture constructor
//! checks the entry height, 0, before the shuffle;
//! a_case_that_mines_leaves_the_chain_as_it_found_it checks the ten unspent
//! outputs. What this case pins, at the state every case enters, is that the
//! transaction index reports exactly the premine outputs no block on the active
//! chain has consumed, read against block contents walked back from the tip;
//! a_case_that_mines_leaves_the_chain_as_it_found_it checks the index while a
//! mined block is on the chain and again after the restorer undoes it.
//!
BOOST_AUTO_TEST_CASE(the_fixture_provides_spendable_coins)
{
    LOCK(cs_main);

    BOOST_REQUIRE(pindexGenesisBlock != nullptr);
    BOOST_REQUIRE(pindexBest != nullptr);
    BOOST_CHECK_EQUAL(nBestHeight, pindexBest->nHeight);

    const CTransaction& coinbase = PremineCoinbase();
    BOOST_CHECK_EQUAL(coinbase.vout.size(), 10u);

    // Walk the active chain from the tip back to genesis, collecting every
    // premine output a block on it spends (a coinstake's kernel is an ordinary
    // input here). The walk is over pprev, never over mapBlockIndex: when this
    // fixture is the second one constructed in the binary, LoadBlockIndex
    // reloads the index records of blocks an earlier fixture committed and then
    // disconnected, and those side-chain spends were rightly undone in the
    // transaction index.
    std::set<uint32_t> spent_on_chain;
    const CBlockIndex* pindex = pindexBest;

    for (; pindex != nullptr && pindex != pindexGenesisBlock; pindex = pindex->pprev) {
        CBlock block;
        BOOST_REQUIRE_MESSAGE(ReadBlockFromDisk(block, pindex, Params().GetConsensus()),
                              "could not read block " << pindex->nHeight << " from disk");

        for (const CTransaction& tx : block.vtx) {
            for (const CTxIn& txin : tx.vin) {
                if (txin.prevout.hash == coinbase.GetHash()) {
                    spent_on_chain.insert(txin.prevout.n);
                }
            }
        }
    }

    BOOST_REQUIRE_MESSAGE(pindex == pindexGenesisBlock, "the tip does not descend from genesis");

    std::set<uint32_t> spendable;
    for (const COutPoint& out : SpendablePremineOutputs()) {
        BOOST_CHECK(out.hash == coinbase.GetHash());
        spendable.insert(out.n);
    }

    std::set<uint32_t> expected;
    for (uint32_t n = 0; n < coinbase.vout.size(); ++n) {
        if (!spent_on_chain.count(n)) expected.insert(n);
    }

    BOOST_CHECK_EQUAL_COLLECTIONS(spendable.begin(), spendable.end(),
                                  expected.begin(), expected.end());
}

//!
//! The loop executes. This is the assertion that has never held: with a mock
//! chain the candidates cannot resolve their inputs, so they are diverted into
//! vOrphan and vecPriority is empty when std::make_heap runs.
//!
BOOST_AUTO_TEST_CASE(mempool_transactions_are_selected_into_the_block)
{
    mempool.clear();

    CAmount fee_a = 0, fee_b = 0, fee_c = 0;
    const CTransaction a = MakeCandidate(0, 1, 900, fee_a);
    const CTransaction b = MakeCandidate(1, 1, 800, fee_b);
    const CTransaction c = MakeCandidate(2, 1, 700, fee_c);

    AddToMempool(a, fee_a);
    AddToMempool(b, fee_b);
    AddToMempool(c, fee_c);

    CAmount fees = 0;
    const std::vector<CTransaction> selected = AssembleBlock(fees);

    BOOST_CHECK_EQUAL(selected.size(), 3u);
    BOOST_CHECK(Contains(selected, a));
    BOOST_CHECK(Contains(selected, b));
    BOOST_CHECK(Contains(selected, c));

    mempool.clear();
}

//!
//! Ordering is by fee RATE, not absolute fee.
//!
//! The heap is keyed on the fee rate (miner.cpp), so a large transaction paying
//! the largest absolute fee in the block still sorts below smaller ones paying
//! a higher rate. Gridcoin's relay schedule is (1 + bytes/1000) * 0.001 GRC, so
//! the effective rate FALLS with size and the two orders genuinely differ.
//!
//! The rate relationship is asserted on the built transactions before the block
//! is assembled: if a size or fee change ever inverted it, this would fail as a
//! bad setup rather than silently testing nothing.
//!
BOOST_AUTO_TEST_CASE(selection_order_is_by_fee_rate_not_absolute_fee)
{
    mempool.clear();

    CAmount small_fee = 0, big_fee = 0;
    const CTransaction small = MakeCandidate(0, 1, 2000, small_fee);
    const CTransaction big = MakeCandidate(1, 60, 300, big_fee);

    // The premise of the case: the big transaction pays MORE in total and LESS
    // per kilobyte.
    BOOST_REQUIRE_GT(big_fee, small_fee);
    BOOST_REQUIRE(Rate(small, small_fee) > Rate(big, big_fee));

    // Added in the "wrong" order, so a loop that merely preserved insertion
    // order would fail.
    AddToMempool(big, big_fee);
    AddToMempool(small, small_fee);

    CAmount fees = 0;
    const std::vector<CTransaction> selected = AssembleBlock(fees);

    BOOST_REQUIRE_EQUAL(selected.size(), 2u);
    BOOST_CHECK_EQUAL(selected[0].GetHash().ToString(), small.GetHash().ToString());
    BOOST_CHECK_EQUAL(selected[1].GetHash().ToString(), big.GetHash().ToString());

    mempool.clear();
}

//!
//! Candidates paying the same fee rate are selected in transaction hash order.
//!
//! The heap breaks a tie in the fee rate on the transaction hash, the lower
//! first, so equal rates come out in the same order on every run. With the
//! double rate this replaced, a tie fell to the transactions' addresses in
//! memory. The miner reads the mempool in txid order, so the order the pair is
//! added in does not reach the heap; what the two passes below change is where
//! the transactions sit, as the cleared mempool frees and reuses its entries.
//! Against the double rate the case fails one of the two passes.
//!
BOOST_AUTO_TEST_CASE(equal_fee_rates_are_selected_in_transaction_hash_order)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    // Two spends of the same shape and fee from different coins. They differ
    // in size only when one signature is a byte shorter, so the first pair of
    // coins whose spends are the same size is used.
    const CAmount fee = 200000;
    std::optional<std::pair<CTransaction, CTransaction>> pair;

    for (size_t i = 0; i < coins.size() && !pair; ++i) {
        const CTransaction first = CreateSpend(PremineCoinbase(), coins[i].n, fee, 1);

        for (size_t j = i + 1; j < coins.size() && !pair; ++j) {
            const CTransaction second = CreateSpend(PremineCoinbase(), coins[j].n, fee, 1);

            if (TxSize(first) == TxSize(second)) pair.emplace(first, second);
        }
    }

    BOOST_REQUIRE_MESSAGE(pair, "no two spendable coins give spends of the same size");

    const bool first_is_lower = pair->first.GetHash() < pair->second.GetHash();
    const CTransaction& low = first_is_lower ? pair->first : pair->second;
    const CTransaction& high = first_is_lower ? pair->second : pair->first;

    // The premise of the case: the same rate, and enough fee to be selected.
    BOOST_REQUIRE(Rate(low, fee) == Rate(high, fee));
    BOOST_REQUIRE_GE(fee, GetMinFee(low));

    for (const bool low_added_first : {true, false}) {
        BOOST_TEST_CONTEXT("lower hash added " << (low_added_first ? "first" : "second")) {
            mempool.clear();

            AddToMempool(low_added_first ? low : high, fee);
            AddToMempool(low_added_first ? high : low, fee);

            CAmount fees = 0;
            const std::vector<CTransaction> selected = AssembleBlock(fees);

            BOOST_REQUIRE_EQUAL(selected.size(), 2u);
            BOOST_CHECK_EQUAL(selected[0].GetHash().ToString(), low.GetHash().ToString());
            BOOST_CHECK_EQUAL(selected[1].GetHash().ToString(), high.GetHash().ToString());
        }
    }

    mempool.clear();
}

//!
//! The fees the loop accumulates reach the coinbase, and they agree with what
//! the mempool entries already recorded.
//!
//! The agreement is worth pinning because the loop recomputes everything: it
//! re-reads the inputs through FetchInputs and recomputes the fee with
//! GetValueIn, ignoring CTxMemPoolEntry::GetFee() entirely. The two are
//! independent paths to the same number.
//!
BOOST_AUTO_TEST_CASE(accumulated_fees_reach_the_coinbase)
{
    mempool.clear();

    CAmount fee_a = 0, fee_b = 0;
    const CTransaction a = MakeCandidate(0, 1, 700, fee_a);
    const CTransaction b = MakeCandidate(1, 4, 700, fee_b);

    AddToMempool(a, fee_a);
    AddToMempool(b, fee_b);

    CAmount fees = 0;
    const std::vector<CTransaction> selected = AssembleBlock(fees);

    BOOST_REQUIRE_EQUAL(selected.size(), 2u);
    BOOST_CHECK_EQUAL(fees, fee_a + fee_b);

    mempool.clear();
}


//!
//! An oversized candidate is SKIPPED, not treated as the end of the block.
//!
//! The guard is a continue, and the difference is observable only when the
//! oversized transaction sorts FIRST: it pays the higher rate here, so a break
//! would end selection before the affordable one is ever popped. Asserting that
//! the small transaction is still in the block is therefore the assertion that
//! distinguishes the two.
//!
//! No -blockmaxsize override is used. Setting it would mean restoring it for
//! every later suite in this binary, and ForceSetArg to the empty string does
//! not restore the default -- it parses as 0, which the miner then clamps to
//! 1000. The transaction is simply built past the real 250000 default instead.
//!
BOOST_AUTO_TEST_CASE(an_oversized_transaction_is_skipped_and_selection_continues)
{
    mempool.clear();

    // A P2PKH output serializes to 34 bytes, so this lands around 251 KB.
    CAmount big_fee = 0, small_fee = 0;
    const CTransaction oversized = MakeCandidate(0, 7400, 800, big_fee);
    const CTransaction small = MakeCandidate(1, 1, 700, small_fee);

    BOOST_REQUIRE_GE(TxSize(oversized), (unsigned int)(MAX_BLOCK_SIZE_GEN / 2));
    BOOST_REQUIRE(Rate(oversized, big_fee) > Rate(small, small_fee));

    AddToMempool(oversized, big_fee);
    AddToMempool(small, small_fee);

    CAmount fees = 0;
    const std::vector<CTransaction> selected = AssembleBlock(fees);

    BOOST_CHECK(!Contains(selected, oversized));
    BOOST_CHECK(Contains(selected, small));
    BOOST_CHECK_EQUAL(fees, small_fee);

    mempool.clear();
}

//!
//! The legacy sigop guard skips its candidate and selection continues.
//!
//! Reaching it needs raw scripts rather than more outputs. Legacy sigops for a
//! P2PKH spend equal the output count, and the size guard runs first at a
//! default -blockmaxsize of 250000, which caps the reachable count near 7350 --
//! well under MAX_BLOCK_SIGOPS. A bare OP_CHECKMULTISIG counts 20 in
//! non-accurate mode, so a kilobyte of them carries about 19900, and the
//! running total starts at 100.
//!
BOOST_AUTO_TEST_CASE(a_sigop_heavy_transaction_is_skipped_and_selection_continues)
{
    mempool.clear();

    CScript sigop_script;
    for (int i = 0; i < 995; ++i) sigop_script << OP_CHECKMULTISIG;

    CAmount heavy_fee = 0, small_fee = 0;
    const CTransaction heavy = MakeCandidateToScript(0, sigop_script, 1, 800, heavy_fee);
    const CTransaction small = MakeCandidate(1, 1, 700, small_fee);

    BOOST_REQUIRE_GE(GetLegacySigOpCount(heavy) + 100u, (unsigned int)MAX_BLOCK_SIGOPS);
    BOOST_REQUIRE_LT(TxSize(heavy), (unsigned int)(MAX_BLOCK_SIZE_GEN / 2));
    BOOST_REQUIRE(Rate(heavy, heavy_fee) > Rate(small, small_fee));

    AddToMempool(heavy, heavy_fee);
    AddToMempool(small, small_fee);

    CAmount fees = 0;
    const std::vector<CTransaction> selected = AssembleBlock(fees);

    BOOST_CHECK(!Contains(selected, heavy));
    BOOST_CHECK(Contains(selected, small));

    mempool.clear();
}

//!
//! A candidate stamped after the block it would go into is skipped.
//!
//!
//! A transaction carrying a MESSAGE contract is not selected once the disable
//! height is reached, and selection continues past it.
//!
//! This is not redundant with the CheckContracts gate. AcceptToMemoryPool
//! evaluates contracts at the height of the block a transaction would ENTER, so
//! one carrying a MESSAGE contract is admitted only while the tip is two blocks
//! or more below the gate -- but such a transaction can miss its last valid
//! block and still be pooled when the disable-height template is assembled.
//! Without the miner guard it is selected, and the staker loses the block to a
//! transaction its own ConnectBlock rejects.
//!
//! The candidate is funded ABOVE the on-time control so that fee-rate ordering
//! cannot be what excludes it: if the guard is deleted this transaction really
//! does land in the block, which is what makes the case discriminate rather than
//! merely pass.
//!
BOOST_AUTO_TEST_CASE(a_message_contract_transaction_is_skipped_at_the_disable_height)
{
    mempool.clear();
    grc_test::StateGuard guard;

    // The template is built at pindexBest->nHeight + 1 (miner.cpp), so pin the
    // gate exactly there rather than guessing a constant that fixture changes
    // could drift away from.
    int template_height = 0;
    {
        LOCK(cs_main);
        BOOST_REQUIRE(pindexBest != nullptr);
        template_height = pindexBest->nHeight + 1;
    }
    gArgs.ForceSetArg("-messagecontractdisableheight", ToString(template_height));

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    const CTransaction with_message = grc_test::CreateSpendWithContract(
        PremineCoinbase(), coins[0].n, 200000,
        GRC::MakeContract<GRC::TxMessage>(GRC::ContractAction::ADD, "stuffed"));
    const CTransaction ordinary = CreateSpend(PremineCoinbase(), coins[1].n, 150000, 1);

    BOOST_REQUIRE(Rate(with_message, 200000) > Rate(ordinary, 150000));

    AddToMempool(with_message, 200000);
    AddToMempool(ordinary, 150000);

    CAmount fees = 0;
    const std::vector<CTransaction> selected = AssembleBlock(fees);

    BOOST_CHECK_MESSAGE(!Contains(selected, with_message),
        "the miner put a MESSAGE-contract transaction in a template at the disable height");
    BOOST_CHECK_MESSAGE(Contains(selected, ordinary),
        "selection did not continue past the skipped transaction");

    mempool.clear();
}

//!
//! From v15 a vote is linked only from a block after its poll's block, so the miner leaves a vote whose poll is still
//! in the memory pool for a later block. A vote spends none of its poll's outputs, so nothing else orders the two. A
//! vote for a poll the pool does not hold is mined as before.
//!
BOOST_AUTO_TEST_CASE(from_v15_a_vote_whose_poll_is_pooled_waits_for_a_later_block)
{
    mempool.clear();
    grc_test::StateGuard guard;

    int template_height = 0;
    {
        LOCK(cs_main);
        BOOST_REQUIRE(pindexBest != nullptr);
        template_height = pindexBest->nHeight + 1;
    }

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 3u);

    GRC::Poll poll(GRC::PollType::SURVEY, GRC::PollWeightType::BALANCE, GRC::PollResponseType::YES_NO_ABSTAIN, 7,
                   "Title", "https://gridcoin.us", "Question?", GRC::Poll::ChoiceList(), 0, Fraction());
    const GRC::Contract poll_contract = GRC::MakeContract<GRC::PollPayload>(
        uint32_t {2}, GRC::ContractAction::ADD, uint32_t {3}, std::move(poll), GRC::PollEligibilityClaim());
    const CTransaction poll_tx = grc_test::CreateSpendWithContract(
        PremineCoinbase(), coins[0].n, 150000, poll_contract, 0, poll_contract.RequiredBurnAmount());

    const auto vote_for = [](const uint256& poll_txid, const uint32_t n) {
        const GRC::Contract contract = GRC::MakeContract<GRC::Vote>(
            uint32_t {2}, GRC::ContractAction::ADD, GRC::Vote::CURRENT_VERSION, poll_txid, std::vector<uint8_t> {0},
            GRC::VoteWeightClaim());
        return grc_test::CreateSpendWithContract(PremineCoinbase(), n, 200000, contract, 0,
                                                 contract.RequiredBurnAmount());
    };
    const CTransaction vote = vote_for(poll_tx.GetHash(), coins[1].n);
    const CTransaction unpooled_poll_vote = vote_for(uint256S("0x01"), coins[2].n);

    AddToMempool(poll_tx, 150000);
    AddToMempool(vote, 200000);
    AddToMempool(unpooled_poll_vote, 200000);

    CAmount fees = 0;
    {
        grc_test::V15HeightGuard v15(template_height);
        const std::vector<CTransaction> selected = AssembleBlock(fees);

        BOOST_CHECK_MESSAGE(!Contains(selected, vote), "from v15 the miner took a vote whose poll is pooled");
        BOOST_CHECK_MESSAGE(Contains(selected, unpooled_poll_vote),
            "from v15 the miner skipped a vote whose poll the pool does not hold");
    }

    mempool.clear();
}

BOOST_AUTO_TEST_CASE(a_transaction_newer_than_the_block_is_skipped)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    // MakeBlockAndCoinstake stamps the block at FixtureTxTime() + 1000.
    const CTransaction late =
        CreateSpend(PremineCoinbase(), coins[0].n, 200000, 1, grc_test::FixtureTxTime() + 5000);
    const CTransaction ontime = CreateSpend(PremineCoinbase(), coins[1].n, 150000, 1);

    BOOST_REQUIRE(Rate(late, 200000) > Rate(ontime, 150000));

    AddToMempool(late, 200000);
    AddToMempool(ontime, 150000);

    CAmount fees = 0;
    const std::vector<CTransaction> selected = AssembleBlock(fees);

    BOOST_CHECK(!Contains(selected, late));
    BOOST_CHECK(Contains(selected, ontime));

    mempool.clear();
}

namespace {

//! A signed spend of premine output \p n with nLockTime \p lock_time. The one
//! input's sequence is non-final, so the lock comparison decides the result:
//! with a final sequence the transaction would be final whatever its lock.
//!
//! Every field is set before signing. SIGHASH_ALL covers nLockTime and
//! nSequence, and the miner's ConnectInputs verifies the signature, so a
//! transaction changed after signing would be dropped there on any build and a
//! case asserting that it is NOT selected could not fail.
CTransaction CreateTimeLockedSpend(uint32_t n, CAmount fee, uint32_t lock_time)
{
    const CTransaction& from = PremineCoinbase();
    BOOST_REQUIRE(n < from.vout.size());

    const CAmount value_out = from.vout[n].nValue - fee;
    BOOST_REQUIRE_MESSAGE(value_out > 0, "fee exceeds the value of the input");

    CMutableTransaction mtx;
    mtx.nTime = static_cast<unsigned int>(grc_test::FixtureTxTime());
    mtx.nLockTime = lock_time;
    mtx.vin.resize(1);
    mtx.vin[0].prevout = COutPoint(from.GetHash(), n);
    mtx.vin[0].nSequence = 0xfffffffe;
    mtx.vout.resize(1);
    mtx.vout[0].nValue = value_out;
    mtx.vout[0].scriptPubKey = grc_test::PremineScript();

    BOOST_REQUIRE(SignSignature(grc_test::PremineKeystore(), from, mtx, 0));

    const CTransaction tx(mtx);
    BOOST_REQUIRE(fee >= GetMinFee(tx));

    return tx;
}

} // anonymous namespace

//!
//! A transaction that is not final at the block's own time is skipped.
//!
//! The miner judges finality at block.GetBlockTime(), the time AcceptBlock uses.
//! MakeBlockAndCoinstake stamps the block at FixtureTxTime() + 1000, and the
//! fixture's mock clock starts later, at or after 1700000000. The two REQUIREs
//! below check that the block and the clock fall where this case needs them,
//! against the block the miner actually fills.
//!
//! `ontime` is built the same way with its lock below the block time. Its selection
//! shows that a spend built by CreateTimeLockedSpend is valid and selectable, so
//! the absence of `locked` is down to its lock and nothing else.
//!
BOOST_AUTO_TEST_CASE(a_transaction_final_only_at_adjusted_time_is_skipped)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    const CTransaction locked =
        CreateTimeLockedSpend(coins[0].n, 200000, grc_test::FixtureTxTime() + 2000);
    const CTransaction ontime =
        CreateTimeLockedSpend(coins[1].n, 150000, grc_test::FixtureTxTime() + 500);

    AddToMempool(locked, 200000);
    AddToMempool(ontime, 150000);

    CBlock block;
    CMutableTransaction coinbase;
    CMutableTransaction coinstake;
    MakeBlockAndCoinstake(block, coinbase, coinstake);

    BOOST_REQUIRE(block.GetBlockTime() <= (int64_t)locked.nLockTime
                  && (int64_t)locked.nLockTime < GetAdjustedTime());
    BOOST_REQUIRE((int64_t)ontime.nLockTime < block.GetBlockTime());

    MrcMap mrc_map;

    {
        LOCK(cs_main);
        BOOST_REQUIRE(pindexBest != nullptr);
        BOOST_REQUIRE(CreateRestOfTheBlock(block, coinbase, coinstake, pindexBest, mrc_map, false));
    }

    BOOST_REQUIRE(block.vtx.size() >= 2);
    const std::vector<CTransaction> selected(block.vtx.begin() + 2, block.vtx.end());

    BOOST_CHECK(!Contains(selected, locked));
    BOOST_CHECK(Contains(selected, ontime));

    mempool.clear();
}

//!
//! A coinstake sitting in the mempool is never selected.
//!
//! The candidate pays a POSITIVE fee above the miner's flat floor, which is
//! what makes the case discriminate: delete the IsCoinStake() term from the
//! enumeration guard and this transaction really does land in the block,
//! because ConnectInputs skips the value and fee tally for coinstakes. A
//! realistic minting coinstake would be excluded by the fee handler either way
//! and would prove nothing.
//!
//! Its coinbase sibling is deliberately not tested. IsCoinBase() implies a null
//! prevout, so with the guard removed the input cannot be fetched, the
//! candidate is dropped as missing inputs before it ever reaches the priority
//! heap, and no fixture state can change that -- the coinbase half of the guard
//! has no reachable behaviour to pin.
//!
namespace {

//! How many SignalsForThisCase objects are alive. TipRestorer refuses to start
//! while one is.
int g_live_signals = 0;

//! Registers the wallet with the validation signals for one case. The
//! signals are inert in this binary until a scheduler is registered
//! (chain_setup.cpp explains why); every signal used here is invoked
//! synchronously, so the scheduler never has to run.
struct SignalsForThisCase {
    CScheduler m_scheduler;
    SignalsForThisCase()
    {
        GetMainSignals().RegisterBackgroundSignalScheduler(m_scheduler);
        RegisterValidationInterface(pwalletMain);
        ++g_live_signals;
    }
    ~SignalsForThisCase()
    {
        --g_live_signals;
        UnregisterValidationInterface(pwalletMain);
        GetMainSignals().UnregisterBackgroundSignalScheduler();
    }
};

//! Puts the -maxmempool cap back however the case exits.
struct MaxSizeRestorer {
    size_t m_saved{mempool.GetMaxSize()};
    ~MaxSizeRestorer() { mempool.SetMaxSize(m_saved); }
};

//! The wallet entries a forced ResendWalletTransactions could relay right now:
//! unconfirmed and depth -1. An inactive one counts only if the resend would
//! offer it back to the mempool (#3382): not abandoned, not a coinbase or
//! coinstake, and VALID on revalidation. Anything else inactive never reaches
//! the count.
//! Empty when nothing a sibling left could be counted as this case's.
std::string DescribeRelayableCandidates()
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    CTxDB txdb("r");
    std::string out;

    for (auto& item : pwalletMain->mapWallet) {
        CWalletTx& wtx = item.second;

        if (wtx.isConfirmed() || wtx.GetDepthInMainChain() != -1) continue;

        const auto* inactive = wtx.state<TxStateInactive>();
        if (inactive && (inactive->m_abandoned || wtx.IsCoinBase() || wtx.IsCoinStake()
                         || wtx.RevalidateTransaction(txdb) != CWalletTx::RevalidateResult::VALID)) {
            continue;
        }

        const char* state = inactive                         ? "inactive, not abandoned"
                          : wtx.state<TxStateInMempool>()    ? "in-mempool tag, not pooled"
                                                             : "unrecognized";

        if (!out.empty()) out += ", ";
        out += item.first.GetHex() + " (" + state + ")";
    }

    return out;
}

} // anonymous namespace

//!
//! A size-limit eviction inside AcceptToMemoryPool reaches the wallet.
//!
//! Lives in this suite because it needs the same chain: AcceptToMemoryPool
//! resolves inputs through the tx index, which only the fixture provides.
//! The validation signals are inert in this binary until a scheduler is
//! registered (chain_setup.cpp explains why), so the case registers one for
//! its own duration; every signal used here is invoked synchronously, so the
//! scheduler never has to run.
//!
//! Discriminates on the wallet's NotifyTransactionChanged for the EVICTED
//! transaction after the second accept. Without the emission in
//! AcceptToMemoryPool the wallet never hears about the eviction and no such
//! notification exists; depth alone would not do, since it is derived live
//! from mempool.exists() and reads -1 either way.
//!
BOOST_AUTO_TEST_CASE(a_size_limit_eviction_reaches_the_wallet)
{
    mempool.clear();

    const SignalsForThisCase signals;
    const MaxSizeRestorer max_size;

    std::vector<std::pair<uint256, ChangeType>> seen;
    boost::signals2::scoped_connection watch = pwalletMain->NotifyTransactionChanged.connect(
        [&seen](CWallet*, const uint256& hash, ChangeType status) { seen.emplace_back(hash, status); });

    CAmount fee_first = 0, fee_second = 0;
    CTransaction first = MakeCandidate(0, 1, 2000, fee_first);
    CTransaction second = MakeCandidate(1, 1, 2000, fee_second);
    const uint256 first_hash = first.GetHash();

    LOCK(cs_main);

    CValidationState state_first;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, first, state_first, nullptr),
                          "first spend rejected: " + state_first.GetRejectReason());
    BOOST_REQUIRE(mempool.exists(first_hash));
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE_MESSAGE(pwalletMain->mapWallet.count(first_hash),
                              "the wallet did not pick up its own spend from the add signal");
    }

    // Room for exactly what is in the pool now, so the next accept has to evict.
    mempool.SetMaxSize(mempool.DynamicMemoryUsage());
    const size_t seen_before = seen.size();

    CValidationState state_second;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, second, state_second, nullptr),
                          "second spend rejected: " + state_second.GetRejectReason());
    BOOST_REQUIRE(mempool.exists(second.GetHash()));
    BOOST_REQUIRE_MESSAGE(!mempool.exists(first_hash), "the size limit did not evict the first spend");

    const auto evicted_notice = std::count_if(seen.begin() + seen_before, seen.end(),
        [&](const std::pair<uint256, ChangeType>& e) { return e.first == first_hash && e.second == CT_UPDATED; });
    BOOST_CHECK_MESSAGE(evicted_notice == 1,
        "expected exactly one CT_UPDATED for the evicted tx, saw " + std::to_string(evicted_notice));

    // Eviction is not a conflict: the state is untouched and depth reads -1 live.
    {
        LOCK(pwalletMain->cs_wallet);
        const CWalletTx& wtx = pwalletMain->mapWallet.at(first_hash);
        BOOST_CHECK(wtx.isInMempool());
        BOOST_CHECK(!wtx.isInactive());
        BOOST_CHECK_EQUAL(wtx.GetDepthInMainChain(), -1);
    }

    mempool.clear();
}

//!
//! An evicted own spend is the input ResendWalletTransactions exists for:
//! unconfirmed, no longer in the mempool, and not conflicted. The forced
//! resend must relay exactly that spend, and nothing while it is still pooled
//! or once it is abandoned.
//!
//! Discriminates on the relayed count. While the spend is in the pool it reads
//! depth 0 and is skipped; after the eviction it reads -1 and is revalidated
//! against the tx index and relayed; abandoned it is neither relayed nor
//! offered back to the mempool. Had the eviction handler marked it conflicted,
//! it would have been offered back instead of relayed as it stood (#3382). The wallet must have nothing to
//! re-announce before the case starts, or the counts would not be this case's.
//! The suite's per-case WalletTxScope keeps a sibling case's resend candidates
//! from leaking in, in any order; it says nothing about entries other suites
//! leave, which is why the entry check below names any relayable candidate it
//! finds rather than only counting it.
//!
BOOST_AUTO_TEST_CASE(a_size_limit_evicted_own_spend_is_rebroadcast)
{
    mempool.clear();

    const SignalsForThisCase signals;
    const MaxSizeRestorer max_size;

    CAmount fee_first = 0, fee_second = 0;
    CTransaction first = MakeCandidate(0, 1, 2000, fee_first);
    CTransaction second = MakeCandidate(1, 1, 2000, fee_second);
    const uint256 first_hash = first.GetHash();

    LOCK(cs_main);

    // Taken BEFORE the call: a forced resend erases every candidate revalidation
    // finds invalid as a side effect, so a count alone cannot say what was there.
    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);
    BOOST_REQUIRE_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);

    CValidationState state_first;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, first, state_first, nullptr),
                          "first spend rejected: " + state_first.GetRejectReason());
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE(pwalletMain->mapWallet.count(first_hash));
    }

    // Still in the pool: nothing to re-announce.
    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);

    mempool.SetMaxSize(mempool.DynamicMemoryUsage());
    CValidationState state_second;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, second, state_second, nullptr),
                          "second spend rejected: " + state_second.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(!mempool.exists(first_hash), "the size limit did not evict the first spend");

    // Evicted: exactly the first spend is relayed; the second is still pooled.
    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 1u);
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_CHECK(pwalletMain->mapWallet.count(first_hash));
    }

    // Abandoned: refused, whatever depth says, and not offered back.
    {
        LOCK(pwalletMain->cs_wallet);
        pwalletMain->mapWallet.at(first_hash).SetTxState(TxStateInactive{true});
    }
    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);
    BOOST_CHECK(!mempool.exists(first_hash));

    mempool.clear();
}

//!
//! An inactive own spend that the mempool would take again is offered back to
//! it and relayed (#3382).
//!
//! The setup is what the disconnect handler leaves when the resurrect loop's
//! offer is refused for a reason that later clears: out of the pool, marked
//! inactive and not abandoned. Nothing used to move it on from there --
//! RelayWalletTransaction refuses inactive, and startup recovery only consults
//! the tx index -- so the count was 0 and the pool stayed empty for good.
//!
//! Discriminates on the count and on the pool: the forced resend must return 1
//! and leave the spend pooled, in-mempool in the wallet, and registered for
//! re-announcement without opening the cancel gate, since peers saw it in a
//! block. A second pass then finds nothing to do.
//!
BOOST_AUTO_TEST_CASE(a_stranded_inactive_own_spend_is_offered_back_and_relayed)
{
    mempool.clear();

    const SignalsForThisCase signals;

    CAmount fee = 0;
    CTransaction spend = MakeCandidate(0, 1, 2000, fee);
    const uint256 hash = spend.GetHash();

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);
    BOOST_REQUIRE_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);

    CValidationState state;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, spend, state, nullptr),
                          "spend rejected: " + state.GetRejectReason());

    // Out of the pool without a signal, then marked inactive, as the disconnect
    // handler leaves it.
    mempool.clear();
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE(pwalletMain->mapWallet.count(hash));
        pwalletMain->mapWallet.at(hash).SetTxState(TxStateInactive{false});
    }

    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 1u);
    BOOST_CHECK(mempool.exists(hash));
    BOOST_CHECK(mempool.IsUnbroadcastTx(hash));
    BOOST_CHECK(!mempool.IsCancellableUnbroadcast(hash));
    {
        LOCK(pwalletMain->cs_wallet);
        const CWalletTx& wtx = pwalletMain->mapWallet.at(hash);
        BOOST_CHECK(wtx.isInMempool());
        BOOST_CHECK_EQUAL(wtx.GetDepthInMainChain(), 0);
    }

    // Pooled again: nothing left to re-announce.
    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);

    mempool.clear();
}

//!
//! An inactive own spend whose conflict is real stays inactive and is not
//! relayed (#3382).
//!
//! Another spend of the same output is pooled, so the mempool refuses the
//! offer (txn-mempool-conflict; replacement is disabled). Discriminates on the
//! pool keeping the competing spend and the wallet entry staying inactive: an
//! offer that bypassed the mempool's verdict, or a relay of the entry as it
//! stood, would show in the count or in the pool.
//!
BOOST_AUTO_TEST_CASE(a_stranded_inactive_spend_whose_conflict_is_real_stays_inactive)
{
    mempool.clear();

    const SignalsForThisCase signals;

    // The same premine output, spent two ways: one output or two.
    CAmount fee_stranded = 0, fee_winner = 0;
    CTransaction stranded = MakeCandidate(0, 1, 2000, fee_stranded);
    CTransaction winner = MakeCandidate(0, 2, 2000, fee_winner);
    const uint256 stranded_hash = stranded.GetHash();
    const uint256 winner_hash = winner.GetHash();
    BOOST_REQUIRE(stranded_hash != winner_hash);

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);
    BOOST_REQUIRE_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);

    CValidationState state_stranded;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, stranded, state_stranded, nullptr),
                          "stranded spend rejected: " + state_stranded.GetRejectReason());
    mempool.clear();
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE(pwalletMain->mapWallet.count(stranded_hash));
        pwalletMain->mapWallet.at(stranded_hash).SetTxState(TxStateInactive{false});
    }

    CValidationState state_winner;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, winner, state_winner, nullptr),
                          "competing spend rejected: " + state_winner.GetRejectReason());

    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);
    BOOST_CHECK(!mempool.exists(stranded_hash));
    BOOST_CHECK(mempool.exists(winner_hash));
    {
        LOCK(pwalletMain->cs_wallet);
        const CWalletTx& wtx = pwalletMain->mapWallet.at(stranded_hash);
        const auto* inactive = wtx.state<TxStateInactive>();
        BOOST_REQUIRE(inactive);
        BOOST_CHECK(!inactive->m_abandoned);
    }

    mempool.clear();
}

BOOST_AUTO_TEST_CASE(a_size_limit_eviction_signals_the_victims_descendants_too)
{
    mempool.clear();

    struct SignalsForThisCase {
        CScheduler m_scheduler;
        SignalsForThisCase()
        {
            GetMainSignals().RegisterBackgroundSignalScheduler(m_scheduler);
            RegisterValidationInterface(pwalletMain);
        }
        ~SignalsForThisCase()
        {
            UnregisterValidationInterface(pwalletMain);
            GetMainSignals().UnregisterBackgroundSignalScheduler();
        }
    } signals;

    struct MaxSizeRestorer {
        size_t m_saved{mempool.GetMaxSize()};
        ~MaxSizeRestorer() { mempool.SetMaxSize(m_saved); }
    } max_size;

    std::vector<std::pair<uint256, ChangeType>> seen;
    boost::signals2::scoped_connection watch = pwalletMain->NotifyTransactionChanged.connect(
        [&seen](CWallet*, const uint256& hash, ChangeType status) { seen.emplace_back(hash, status); });

    // The parent takes the LOWEST feerate in the pool so the trim selects it as
    // the primary victim; the child (spending the parent's in-pool output)
    // rides a higher rate and is erased only through remove()'s recursive
    // descendant branch -- the path whose signal this case pins.
    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);
    CTransaction parent = CreateSpend(PremineCoinbase(), coins[0].n, 100000, 1);
    CTransaction child = CreateSpend(parent, 0, 300000, 1);
    BOOST_REQUIRE_GE(CAmount{100000}, GetMinFee(parent));
    const uint256 parent_hash = parent.GetHash();
    const uint256 child_hash = child.GetHash();

    LOCK(cs_main);

    CValidationState state_parent, state_child;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, parent, state_parent, nullptr),
                          "parent rejected: " + state_parent.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, child, state_child, nullptr),
                          "child rejected: " + state_child.GetRejectReason());
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE(pwalletMain->mapWallet.count(parent_hash));
        BOOST_REQUIRE(pwalletMain->mapWallet.count(child_hash));
    }

    // Room for exactly what is in the pool now, so the next accept has to evict.
    mempool.SetMaxSize(mempool.DynamicMemoryUsage());
    const size_t seen_before = seen.size();

    CAmount fee_third = 0;
    CTransaction third = MakeCandidate(1, 1, 2000, fee_third);
    CValidationState state_third;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, third, state_third, nullptr),
                          "third spend rejected: " + state_third.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(!mempool.exists(parent_hash), "the size limit did not evict the parent");
    BOOST_REQUIRE_MESSAGE(!mempool.exists(child_hash),
                          "the recursive removal did not take the child with the parent");

    for (const uint256& hash : {parent_hash, child_hash}) {
        const auto notices = std::count_if(seen.begin() + seen_before, seen.end(),
            [&](const std::pair<uint256, ChangeType>& e) { return e.first == hash && e.second == CT_UPDATED; });
        BOOST_CHECK_MESSAGE(notices == 1,
            "expected exactly one CT_UPDATED for " + hash.GetHex() + ", saw " + std::to_string(notices));
    }

    mempool.clear();
}

namespace {

//! Sign a spend of every outpoint in \p inputs to one PremineScript() output,
//! paying \p fee. CreateSpend takes a single parent; the cascade case needs a
//! transaction with two, and the revalidation-order case a version 1 one.
CTransaction CreateSignedSpend(const std::vector<std::pair<CTransaction, uint32_t>>& inputs, CAmount fee,
                               int version = CTransaction::CURRENT_VERSION)
{
    CMutableTransaction mtx;
    mtx.nVersion = version;
    mtx.nTime = static_cast<unsigned int>(grc_test::FixtureTxTime());

    CAmount value_in = 0;
    for (const auto& [from, n] : inputs) {
        BOOST_REQUIRE(n < from.vout.size());
        mtx.vin.emplace_back(COutPoint(from.GetHash(), n));
        value_in += from.vout[n].nValue;
    }

    BOOST_REQUIRE_MESSAGE(value_in > fee, "fee exceeds the value of the inputs");
    mtx.vout.emplace_back(value_in - fee, grc_test::PremineScript());

    for (unsigned int i = 0; i < inputs.size(); ++i) {
        BOOST_REQUIRE_MESSAGE(SignSignature(grc_test::PremineKeystore(), inputs[i].first, mtx, i),
                              "failed to sign input " << i);
    }

    return CTransaction(mtx);
}

//! How many \p status notices \p seen holds for \p hash from index \p from on.
long CountNotices(const std::vector<std::pair<uint256, ChangeType>>& seen, size_t from,
                  const uint256& hash, ChangeType status)
{
    return std::count_if(seen.begin() + from, seen.end(),
        [&](const std::pair<uint256, ChangeType>& e) { return e.first == hash && e.second == status; });
}

bool InWallet(const uint256& hash)
{
    LOCK(pwalletMain->cs_wallet);
    return pwalletMain->mapWallet.count(hash) != 0;
}

//! Whether the wallet marks output \p n of \p hash spent -- the vfSpent bit
//! coin selection reads.
bool OwnOutputSpent(const uint256& hash, unsigned int n)
{
    LOCK(pwalletMain->cs_wallet);
    const auto it = pwalletMain->mapWallet.find(hash);
    BOOST_REQUIRE_MESSAGE(it != pwalletMain->mapWallet.end(), "no wallet entry for " << hash.GetHex());
    return it->second.IsSpent(n);
}

//! Empty the pool with the wallet still treating its own entries as pooled:
//! mempool.clear() tells the wallet nothing, so the tag survives and the depth
//! reads -1 live -- the resend loop's input, reached without an eviction.
void DropFromPoolSilently()
{
    mempool.clear();
}

//! Puts the chain back to the tip it found, however the case exits. The cases
//! share one chain, and each block a case mines stakes one coin, often a
//! premine output, which the transaction index then records as spent for every
//! case after it. Every case that mines declares one before anything else, or
//! holds one in an inner scope around its mining with no SignalsForThisCase
//! alive, so it runs after the locals that scope holds: no SignalsForThisCase
//! is alive then, and RegisterBackgroundSignalScheduler takes only one
//! scheduler; the case's argument guards are already restored, as for the
//! fixture's own rewind; and the per-case WalletTxScope runs after it, erasing
//! the coinstakes the disconnect left inactive as it does for the
//! orphaned-coinstake case. The constructor fails the case if a
//! SignalsForThisCase is already alive (g_live_signals), rather than let the
//! destructor trip that scheduler assert. The wallet hears each disconnect, as
//! in ReorganizeWithTheWallet, which frees the outputs those coinstakes staked.
//! A disconnect offers a block's other transactions back to the pool, and
//! FixSpentCoins keeps an output a pooled transaction spends marked spent, so
//! the pool is emptied afterwards.
struct TipRestorer {
    uint256 m_tip;

    TipRestorer()
    {
        BOOST_REQUIRE_MESSAGE(g_live_signals == 0, "declare TipRestorer before any SignalsForThisCase");

        LOCK(cs_main);
        m_tip = hashBestChain;
    }

    ~TipRestorer()
    {
        {
            LOCK(cs_main);
            if (hashBestChain == m_tip) return;
        }

        {
            const SignalsForThisCase signals;
            const bool restored = ForceReorganizeToHash(m_tip);
            BOOST_CHECK_MESSAGE(restored, "could not put the chain back to " << m_tip.ToString());
        }

        mempool.clear();
    }

    TipRestorer(const TipRestorer&) = delete;
    TipRestorer& operator=(const TipRestorer&) = delete;
};

} // anonymous namespace

//!
//! An own transaction whose parent was evicted with it is kept, not erased.
//!
//! A size eviction takes the victim's in-pool descendants too. Both stay in the
//! wallet as resend candidates, and the parent is still valid, so the forced
//! resend relays it. The child's input is then in neither the transaction index
//! nor the pool -- relaying only announces, it does not re-pool -- which is
//! "inputs not resolvable", not "invalid". The child has to be left for a later
//! pass. Erasing it, as the resend did while the two outcomes shared one bool,
//! drops a valid transaction peers may still hold and releases its input.
//!
//! Discriminates on the child's wallet entry, its CT_DELETED notice and the
//! parent output it spends, after the first pass; and on the second pass, once
//! the parent is back in the pool (the restart re-accept does exactly that),
//! the child is relayed -- which an erased child cannot be. The first pass's
//! count of 1 pins the other half: the child is skipped, not relayed alongside
//! its parent into peers that cannot resolve it.
//!
BOOST_AUTO_TEST_CASE(a_child_evicted_with_its_parent_is_kept_for_a_later_pass)
{
    mempool.clear();

    const SignalsForThisCase signals;
    const MaxSizeRestorer max_size;

    std::vector<std::pair<uint256, ChangeType>> seen;
    boost::signals2::scoped_connection watch = pwalletMain->NotifyTransactionChanged.connect(
        [&seen](CWallet*, const uint256& hash, ChangeType status) { seen.emplace_back(hash, status); });

    // A different premine output and fee pair from the descendants case above,
    // so the two cases' transactions never share a txid. The parent takes the
    // lowest rate in the pool so the trim picks it as the primary victim.
    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 4u);
    const CTransaction parent = CreateSpend(PremineCoinbase(), coins[2].n, 100000, 1);
    const CTransaction child = CreateSpend(parent, 0, 300000, 1);
    BOOST_REQUIRE_GE(CAmount{100000}, GetMinFee(parent));
    const uint256 parent_hash = parent.GetHash();
    const uint256 child_hash = child.GetHash();

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

    CTransaction parent_in = parent, child_in = child;
    CValidationState state_parent, state_child;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, parent_in, state_parent, nullptr),
                          "parent rejected: " + state_parent.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, child_in, state_child, nullptr),
                          "child rejected: " + state_child.GetRejectReason());
    BOOST_REQUIRE(InWallet(parent_hash));
    BOOST_REQUIRE(InWallet(child_hash));
    BOOST_REQUIRE_MESSAGE(OwnOutputSpent(parent_hash, 0), "the child's spend of the parent is not recorded");

    mempool.SetMaxSize(mempool.DynamicMemoryUsage());

    CAmount fee_third = 0;
    CTransaction third = MakeCandidate(3, 1, 2000, fee_third);
    CValidationState state_third;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, third, state_third, nullptr),
                          "third spend rejected: " + state_third.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(!mempool.exists(parent_hash), "the size limit did not evict the parent");
    BOOST_REQUIRE_MESSAGE(!mempool.exists(child_hash), "the recursive removal did not take the child");
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE_EQUAL(pwalletMain->mapWallet.at(parent_hash).GetDepthInMainChain(), -1);
        BOOST_REQUIRE_EQUAL(pwalletMain->mapWallet.at(child_hash).GetDepthInMainChain(), -1);
    }

    // First pass: the parent is relayed, the child is skipped.
    const size_t seen_before = seen.size();
    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 1u);

    BOOST_CHECK_MESSAGE(InWallet(child_hash), "the child was erased from the wallet");
    BOOST_CHECK_EQUAL(CountNotices(seen, seen_before, child_hash, CT_DELETED), 0);
    BOOST_CHECK_MESSAGE(OwnOutputSpent(parent_hash, 0),
                        "the parent output the child spends was released");

    // Second pass, with the parent re-pooled: now the child resolves and is relayed.
    mempool.SetMaxSize(max_size.m_saved);
    CTransaction parent_again = parent;
    CValidationState state_again;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, parent_again, state_again, nullptr),
                          "parent not re-accepted: " + state_again.GetRejectReason());
    BOOST_REQUIRE(mempool.exists(parent_hash));

    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 1u);

    mempool.clear();
}

//!
//! The control for the case above: a transaction revalidation finds invalid is
//! still erased, still announced as deleted, and its input still released.
//!
//! The invalidity is the MESSAGE disable height, which is the shape the input
//! release was added for: valid when pooled, permanently unmineable once the
//! next block is past the gate, and out of the pool without the sweep having
//! seen it. Nothing else tests that release, so this case also pins it.
//!
BOOST_AUTO_TEST_CASE(an_invalid_resend_candidate_is_erased_and_its_input_released)
{
    mempool.clear();

    const SignalsForThisCase signals;

    std::vector<std::pair<uint256, ChangeType>> seen;
    boost::signals2::scoped_connection watch = pwalletMain->NotifyTransactionChanged.connect(
        [&seen](CWallet*, const uint256& hash, ChangeType status) { seen.emplace_back(hash, status); });

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 5u);
    const COutPoint coin = coins[4];

    const GRC::Contract contract = GRC::MakeContract<GRC::TxMessage>(GRC::ContractAction::ADD, "resend");
    CTransaction message = grc_test::CreateSpendWithContract(
        PremineCoinbase(), coin.n, 200000, contract, 0, contract.RequiredBurnAmount());
    const uint256 message_hash = message.GetHash();

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

    CValidationState state;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, message, state, nullptr),
                          "message rejected below the gate: " + state.GetRejectReason());
    BOOST_REQUIRE(InWallet(message_hash));
    BOOST_REQUIRE_MESSAGE(OwnOutputSpent(coin.hash, coin.n), "the spend of the premine coin is not recorded");

    DropFromPoolSilently();
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE_EQUAL(pwalletMain->mapWallet.at(message_hash).GetDepthInMainChain(), -1);
    }

    // The next block is the first that refuses MESSAGE.
    grc_test::ForcedArgGuard gate("messagecontractdisableheight", ToString(nBestHeight + 1));

    const size_t seen_before = seen.size();
    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);

    BOOST_CHECK_MESSAGE(!InWallet(message_hash), "the invalid transaction was kept");
    BOOST_CHECK_EQUAL(CountNotices(seen, seen_before, message_hash, CT_DELETED), 1);
    BOOST_CHECK_MESSAGE(!OwnOutputSpent(coin.hash, coin.n), "the invalid transaction's input stays locked");

    mempool.clear();
}

//!
//! Erasing an invalid transaction takes its own descendants with it, and
//! releases what THEY spent.
//!
//! The child spends the invalid parent's output and a second, confirmed own
//! coin. Its revalidation reads the missing parent as "inputs not resolvable",
//! which alone would keep it -- and keep the confirmed coin marked spent by a
//! transaction that can never confirm. So the erase has to reach it.
//!
//! Discriminates on the confirmed coin's spent bit after one pass, and on both
//! wallet entries and their CT_DELETED notices.
//!
BOOST_AUTO_TEST_CASE(an_erased_transaction_takes_its_own_descendants_with_it)
{
    mempool.clear();

    const SignalsForThisCase signals;

    std::vector<std::pair<uint256, ChangeType>> seen;
    boost::signals2::scoped_connection watch = pwalletMain->NotifyTransactionChanged.connect(
        [&seen](CWallet*, const uint256& hash, ChangeType status) { seen.emplace_back(hash, status); });

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);
    const COutPoint message_coin = coins[0];
    const COutPoint co_input = coins[1];

    const GRC::Contract contract = GRC::MakeContract<GRC::TxMessage>(GRC::ContractAction::ADD, "cascade");
    CTransaction message = grc_test::CreateSpendWithContract(
        PremineCoinbase(), message_coin.n, 200000, contract, 0, contract.RequiredBurnAmount());
    CTransaction child = CreateSignedSpend({{message, 0}, {PremineCoinbase(), co_input.n}}, 300000);
    const uint256 message_hash = message.GetHash();
    const uint256 child_hash = child.GetHash();

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

    CValidationState state_message, state_child;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, message, state_message, nullptr),
                          "message rejected below the gate: " + state_message.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, child, state_child, nullptr),
                          "child rejected: " + state_child.GetRejectReason());
    BOOST_REQUIRE(InWallet(message_hash));
    BOOST_REQUIRE(InWallet(child_hash));
    BOOST_REQUIRE_MESSAGE(OwnOutputSpent(co_input.hash, co_input.n), "the child's co-input is not marked spent");

    DropFromPoolSilently();

    grc_test::ForcedArgGuard gate("messagecontractdisableheight", ToString(nBestHeight + 1));

    const size_t seen_before = seen.size();
    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);

    BOOST_CHECK_MESSAGE(!InWallet(message_hash), "the invalid parent was kept");
    BOOST_CHECK_MESSAGE(!InWallet(child_hash), "the invalid parent's child was kept");
    BOOST_CHECK_EQUAL(CountNotices(seen, seen_before, message_hash, CT_DELETED), 1);
    BOOST_CHECK_EQUAL(CountNotices(seen, seen_before, child_hash, CT_DELETED), 1);
    BOOST_CHECK_MESSAGE(!OwnOutputSpent(co_input.hash, co_input.n),
                        "the confirmed coin the child spent stays locked");

    mempool.clear();
}

//!
//! A verdict that does not depend on the inputs is not hidden by inputs that
//! cannot be resolved.
//!
//! An unsent version 1 transaction is erased on sight, whatever it spends. This
//! one spends a parent that is nowhere -- never pooled, never mined -- so if the
//! input lookup ran first it would read "not resolvable" and the transaction
//! would be kept for a later pass that can never change the verdict.
//!
BOOST_AUTO_TEST_CASE(an_input_independent_verdict_beats_an_unresolvable_input)
{
    mempool.clear();

    std::vector<std::pair<uint256, ChangeType>> seen;
    boost::signals2::scoped_connection watch = pwalletMain->NotifyTransactionChanged.connect(
        [&seen](CWallet*, const uint256& hash, ChangeType status) { seen.emplace_back(hash, status); });

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 3u);

    // The parent exists only here: it is signed but never offered to the pool.
    const CTransaction nowhere = CreateSpend(PremineCoinbase(), coins[2].n, 150000, 1);
    const CTransaction v1 = CreateSignedSpend({{nowhere, 0}}, 150000, /*version=*/1);
    const uint256 v1_hash = v1.GetHash();
    BOOST_REQUIRE_EQUAL(v1.nVersion, 1);

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

    {
        LOCK(pwalletMain->cs_wallet);

        CWalletDB walletdb(pwalletMain->strWalletFile);
        CWalletTx planted(pwalletMain, v1);
        BOOST_REQUIRE(pwalletMain->AddToWallet(planted, &walletdb));

        CWalletTx& wtx = pwalletMain->mapWallet.at(v1_hash);
        wtx.SetTxState(TxStateInMempool{});
        BOOST_REQUIRE_EQUAL(wtx.GetDepthInMainChain(), -1);
    }

    const size_t seen_before = seen.size();
    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);

    BOOST_CHECK_MESSAGE(!InWallet(v1_hash), "the unsent version 1 transaction was kept");
    BOOST_CHECK_EQUAL(CountNotices(seen, seen_before, v1_hash, CT_DELETED), 1);
}

//!
//! The same for AcceptToMemoryPool's claim rule: from V15 (switched on here for
//! the case) a claim in a transaction that is not a coinbase can never be
//! accepted, so it is erased even though its input cannot be resolved.
//!
//! The claim is well formed and passes contract validation (CLAIM falls to the
//! permissive handler), so only the claim rule can erase it; without that rule
//! the missing parent reads "not resolvable" and the transaction is kept.
//!
BOOST_AUTO_TEST_CASE(a_claim_outside_a_coinbase_is_erased_whatever_its_inputs)
{
    mempool.clear();
    grc_test::V15HeightGuard v15(0);

    std::vector<std::pair<uint256, ChangeType>> seen;
    boost::signals2::scoped_connection watch = pwalletMain->NotifyTransactionChanged.connect(
        [&seen](CWallet*, const uint256& hash, ChangeType status) { seen.emplace_back(hash, status); });

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 3u);

    GRC::Claim claim;
    claim.m_version = GRC::Claim::CURRENT_VERSION;
    claim.m_client_version = "test";
    claim.m_mining_id = GRC::MiningId::ForNoncruncher();
    claim.m_block_subsidy = 1;
    const GRC::Contract contract = GRC::MakeContract<GRC::Claim>(GRC::ContractAction::ADD, claim);
    BOOST_REQUIRE(contract.WellFormed());

    // The parent exists only here: it is signed but never offered to the pool. No
    // burn: a claim's required burn is MAX_MONEY, so that no one can send one by
    // hand, and nothing on this path gets as far as checking it.
    const CTransaction nowhere = CreateSpend(PremineCoinbase(), coins[2].n, 150000, 1);
    const CTransaction loose = grc_test::CreateSpendWithContract(nowhere, 0, 150000, contract, 0, 0);
    const uint256 loose_hash = loose.GetHash();

    LOCK(cs_main);
    BOOST_REQUIRE(IsV15Enabled(nBestHeight + 1));

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

    {
        int DoS = 0;
        BOOST_REQUIRE_MESSAGE(GRC::ValidateContracts(loose, DoS), "contract validation alone refuses the claim");
    }

    {
        LOCK(pwalletMain->cs_wallet);

        CWalletDB walletdb(pwalletMain->strWalletFile);
        CWalletTx planted(pwalletMain, loose);
        BOOST_REQUIRE(pwalletMain->AddToWallet(planted, &walletdb));

        CWalletTx& wtx = pwalletMain->mapWallet.at(loose_hash);
        wtx.SetTxState(TxStateInMempool{});
        BOOST_REQUIRE_EQUAL(wtx.GetDepthInMainChain(), -1);
    }

    const size_t seen_before = seen.size();
    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);

    BOOST_CHECK_MESSAGE(!InWallet(loose_hash), "the claim outside a coinbase was kept");
    BOOST_CHECK_EQUAL(CountNotices(seen, seen_before, loose_hash, CT_DELETED), 1);
}

//!
//! The same for contract validation: a contract GRC::ValidateContracts refuses is
//! refused whatever the inputs turn out to be, so the transaction is erased even
//! though its input cannot be resolved.
//!
//! It is not a claim, it is version 2, and CheckTransaction reads no contracts,
//! so only contract validation can erase it: a default beacon payload is
//! malformed, and the beacon handler refuses it before it reads any chain state.
//! With that check moved back after FetchInputs, the missing parent reads "not
//! resolvable" and the transaction is kept.
//!
BOOST_AUTO_TEST_CASE(a_contract_validation_refusal_is_erased_whatever_its_inputs)
{
    mempool.clear();

    std::vector<std::pair<uint256, ChangeType>> seen;
    boost::signals2::scoped_connection watch = pwalletMain->NotifyTransactionChanged.connect(
        [&seen](CWallet*, const uint256& hash, ChangeType status) { seen.emplace_back(hash, status); });

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 3u);

    const GRC::Contract contract = GRC::MakeContract<GRC::BeaconPayload>(GRC::ContractAction::ADD);
    BOOST_REQUIRE(contract.m_type == GRC::ContractType::BEACON);

    // The parent exists only here: it is signed but never offered to the pool.
    const CTransaction nowhere = CreateSpend(PremineCoinbase(), coins[2].n, 150000, 1);
    const CTransaction bad = grc_test::CreateSpendWithContract(nowhere, 0, 150000, contract, 0, 0);
    const uint256 bad_hash = bad.GetHash();
    BOOST_REQUIRE_EQUAL(bad.nVersion, 2);

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

    {
        CValidationState state;
        BOOST_REQUIRE_MESSAGE(CheckTransaction(bad, state), "CheckTransaction alone refuses it");
        int DoS = 0;
        BOOST_REQUIRE_MESSAGE(!GRC::ValidateContracts(bad, DoS), "contract validation accepts it");
    }

    {
        LOCK(pwalletMain->cs_wallet);

        CWalletDB walletdb(pwalletMain->strWalletFile);
        CWalletTx planted(pwalletMain, bad);
        BOOST_REQUIRE(pwalletMain->AddToWallet(planted, &walletdb));

        CWalletTx& wtx = pwalletMain->mapWallet.at(bad_hash);
        wtx.SetTxState(TxStateInMempool{});
        BOOST_REQUIRE_EQUAL(wtx.GetDepthInMainChain(), -1);
    }

    const size_t seen_before = seen.size();
    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);

    BOOST_CHECK_MESSAGE(!InWallet(bad_hash), "the transaction contract validation refuses was kept");
    BOOST_CHECK_EQUAL(CountNotices(seen, seen_before, bad_hash, CT_DELETED), 1);
}

//!
//! Erasing a transaction does not release an output another, still-standing
//! wallet transaction spends.
//!
//! The owner abandons a MESSAGE spend, which releases its coin, and spends the
//! coin again in an ordinary transaction that is pooled. The abandoned spend is
//! still a resend candidate -- inactive reads depth -1 -- and once the next block
//! is past the disable height revalidation finds it invalid and erases it. The
//! erase must not clear the coin's spent bit: the pooled respend set it too, and
//! vfSpent cannot say whose it is. Cleared, the coin would be offered to coin
//! selection while the pooled transaction spends it.
//!
//! Discriminates on that bit after the pass; the erase itself is asserted so the
//! case cannot pass by the transaction simply being kept.
//!
BOOST_AUTO_TEST_CASE(an_erase_leaves_an_output_a_standing_transaction_spends)
{
    mempool.clear();

    const SignalsForThisCase signals;

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 5u);
    const COutPoint coin = coins[4];

    // Same coin as the invalid-candidate case, different message text, so the
    // two cases never share a txid.
    const GRC::Contract contract = GRC::MakeContract<GRC::TxMessage>(GRC::ContractAction::ADD, "respent");
    CTransaction abandoned = grc_test::CreateSpendWithContract(
        PremineCoinbase(), coin.n, 200000, contract, 0, contract.RequiredBurnAmount());
    CTransaction respend = CreateSpend(PremineCoinbase(), coin.n, 150000, 1);
    const uint256 abandoned_hash = abandoned.GetHash();

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

    CValidationState state_abandoned;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, abandoned, state_abandoned, nullptr),
                          "message rejected below the gate: " + state_abandoned.GetRejectReason());
    DropFromPoolSilently();

    BOOST_REQUIRE(pwalletMain->AbandonTransaction(abandoned_hash));
    BOOST_REQUIRE_MESSAGE(!OwnOutputSpent(coin.hash, coin.n), "abandoning did not release the coin");

    CValidationState state_respend;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, respend, state_respend, nullptr),
                          "respend rejected: " + state_respend.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(OwnOutputSpent(coin.hash, coin.n), "the pooled respend did not mark the coin spent");
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE_EQUAL(pwalletMain->mapWallet.at(abandoned_hash).GetDepthInMainChain(), -1);
    }

    grc_test::ForcedArgGuard gate("messagecontractdisableheight", ToString(nBestHeight + 1));

    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);

    BOOST_REQUIRE_MESSAGE(!InWallet(abandoned_hash), "the invalid abandoned spend was kept, so nothing was tested");
    BOOST_CHECK_MESSAGE(OwnOutputSpent(coin.hash, coin.n),
                        "the erase released a coin the pooled respend still spends");

    mempool.clear();
}

BOOST_AUTO_TEST_CASE(a_coinstake_in_the_mempool_is_never_selected)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    const CAmount coinstake_fee = 200000;
    const CTransaction coinstake =
        grc_test::CreateCoinstakeShaped(PremineCoinbase(), coins[0].n, coinstake_fee);
    const CTransaction ordinary = CreateSpend(PremineCoinbase(), coins[1].n, 150000, 1);

    // Above the flat GMF_BLOCK floor, so the fee handler is not what excludes it.
    BOOST_REQUIRE_GE(coinstake_fee, GetMinFee(coinstake));
    BOOST_REQUIRE(coinstake.IsCoinStake());

    AddToMempool(coinstake, coinstake_fee);
    AddToMempool(ordinary, 150000);

    CAmount fees = 0;
    const std::vector<CTransaction> selected = AssembleBlock(fees);

    BOOST_CHECK(!Contains(selected, coinstake));
    BOOST_CHECK(Contains(selected, ordinary));
    BOOST_CHECK_EQUAL(fees, 150000);

    mempool.clear();
}

//! Helper: is \p txid in the wallet and marked abandoned?
//!
//! Abandonment is the sweep's signature effect. Nothing else in a mined block
//! produces it, which is what makes it the discriminator between the two cases
//! below.
bool IsAbandonedInWallet(const uint256& txid)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    const auto it = pwalletMain->mapWallet.find(txid);
    if (it == pwalletMain->mapWallet.end()) return false;

    const auto* inactive = it->second.state<TxStateInactive>();
    return inactive != nullptr && inactive->m_abandoned;
}

//! Put \p tx in the wallet so the abandon half of the sweep has something to act
//! on. AddToMempool bypasses validation and the signals, so nothing tells the
//! wallet about it; add it directly, which is what accounting_tests does.
void PutInWallet(const CTransaction& tx)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    CWalletDB walletdb(pwalletMain->strWalletFile);
    CWalletTx wtx(pwalletMain, tx);
    pwalletMain->AddToWallet(wtx, &walletdb);
}

//!
//! A case that mines leaves the chain as it found it, so every case finds all
//! ten premine outputs unspent whatever ran before it (TipRestorer). Checks the
//! tip, the transaction index and the wallet once the restorer around one
//! mined block is gone, and the index while that block is on the chain.
//!
BOOST_AUTO_TEST_CASE(a_case_that_mines_leaves_the_chain_as_it_found_it)
{
    mempool.clear();

    uint256 tip_before;
    {
        LOCK(cs_main);
        tip_before = hashBestChain;
    }

    // Each case that mines holds a TipRestorer, so none has left a premine
    // output spent, whatever ran before this one.
    BOOST_REQUIRE_EQUAL(SpendablePremineOutputs().size(), PremineCoinbase().vout.size());

    COutPoint kernel;
    uint256 coinstake_hash;
    {
        const TipRestorer restore_tip;

        CBlock block;
        std::string err;
        BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);
        // sign-compare checked: size() is size_t; 1U is a non-negative literal, so both sides are unsigned.
        BOOST_REQUIRE(block.vtx.size() > 1U && block.vtx[1].IsCoinStake());
        BOOST_REQUIRE(WITH_LOCK(cs_main, return hashBestChain) != tip_before);

        kernel = block.vtx[1].vin[0].prevout;
        coinstake_hash = block.vtx[1].GetHash();

        // With the block on the chain, the index records its kernel spent.
        BOOST_REQUIRE(kernel.hash == PremineCoinbase().GetHash());
        const std::vector<COutPoint> during = SpendablePremineOutputs();
        BOOST_CHECK_EQUAL(during.size(), PremineCoinbase().vout.size() - 1);
        BOOST_CHECK(std::find(during.begin(), during.end(), kernel) == during.end());
    }

    {
        LOCK(cs_main);
        BOOST_CHECK_EQUAL(hashBestChain.ToString(), tip_before.ToString());
    }
    BOOST_CHECK_EQUAL(SpendablePremineOutputs().size(), PremineCoinbase().vout.size());
    BOOST_CHECK_MESSAGE(!OwnOutputSpent(kernel.hash, kernel.n), "the wallet still marks the staked output spent");
    {
        LOCK(pwalletMain->cs_wallet);
        const auto it = pwalletMain->mapWallet.find(coinstake_hash);
        BOOST_CHECK_MESSAGE(it == pwalletMain->mapWallet.end() || !it->second.isConfirmed(),
                            "the wallet still holds the coinstake of the undone block as confirmed");
    }
}

//!
//! Undoing a block that carries a pooled spend offers the spend back to the
//! pool. TipRestorer empties the pool afterwards, so no later case finds an
//! output that a pooled spend still holds.
//!
BOOST_AUTO_TEST_CASE(a_restored_tip_leaves_no_re_offered_spend_in_the_pool)
{
    mempool.clear();

    uint256 tip_before;
    {
        LOCK(cs_main);
        tip_before = hashBestChain;
    }

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    // sign-compare checked: size() is size_t; 1u is a non-negative literal, so both sides are unsigned.
    BOOST_REQUIRE_GE(coins.size(), 1u);

    // A fee no other case here uses, so the spend's txid is this case's own.
    CTransaction spend = CreateSpend(PremineCoinbase(), coins[0].n, 490000, 1);
    BOOST_REQUIRE_GE(CAmount{490000}, GetMinFee(spend));

    {
        const SignalsForThisCase signals;
        LOCK(cs_main);

        CValidationState state;
        BOOST_CHECK_EQUAL(g_live_signals, 1);
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, spend, state, nullptr),
                              "spend rejected: " + state.GetRejectReason());
        BOOST_REQUIRE(OwnOutputSpent(coins[0].hash, coins[0].n));
    }

    {
        const TipRestorer restore_tip;

        CBlock block;
        std::string err;
        BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);
        BOOST_REQUIRE_MESSAGE(Contains(block.vtx, spend), "the block left out the pooled spend");
    }

    BOOST_REQUIRE_MESSAGE(WITH_LOCK(cs_main, return hashBestChain) == tip_before,
                          "the restorer did not rewind, so the pool check below would prove nothing");
    BOOST_CHECK_MESSAGE(!mempool.exists(spend.GetHash()),
                        "the restorer left the spend the disconnect re-offered in the pool");

    mempool.clear();
}

//!
//! The activation sweep, end to end through real block connection.
//!
//! The txmempool cases cover the pieces in isolation -- the entry tag, the
//! counter, recursive remove() -- and would all still pass if the height
//! predicate in ReorganizeChain, the lookup loop, or the AbandonTransaction
//! integration stopped working. This is the case that executes that branch:
//! a MESSAGE transaction and a child of it are pooled, a real block is mined
//! that carries the chain across the configured height, and the sweep has to
//! take both out of the pool and release the wallet's inputs.
//!
BOOST_AUTO_TEST_CASE(a_pooled_message_transaction_is_swept_when_the_chain_crosses_the_height)
{
    const TipRestorer restore_tip;
    mempool.clear();

    int mined_height = 0;
    {
        LOCK(cs_main);
        BOOST_REQUIRE(pindexBest != nullptr);
        mined_height = pindexBest->nHeight + 1;
    }

    // ONE ABOVE the block about to be mined, which is what makes this case pin
    // the sweep's "+ 1". The sweep asks !IsMessageContractEnabled(pindex->
    // nHeight + 1), so connecting this block must fire it because the NEXT block
    // is the first that refuses MESSAGE; a predicate reading pindex->nHeight
    // would not fire here at all. An earlier version put the gate AT the mined
    // block, where BOTH predicates fire and the "+ 1" was therefore unpinned.
    //
    // ForcedArgGuard, not StateGuard: this case mines, and StateGuard would
    // restore nBestHeight and erase the block index before the suite fixture's
    // teardown can rewind the committed chain (see state_guard.h).
    grc_test::ForcedArgGuard gate("messagecontractdisableheight", ToString(mined_height + 1));

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 1u);

    // The burn matters: without it CheckContracts rejects the transaction on the
    // fee rule and a block carrying it is refused, so the case would pass for the
    // wrong reason -- "not mined" would mean malformed, not gated.
    const GRC::Contract contract =
        GRC::MakeContract<GRC::TxMessage>(GRC::ContractAction::ADD, "stuffed");

    // Stamped past the block being mined so the miner's own timestamp guard
    // (miner.cpp) leaves it out of the template. It is still perfectly VALID for
    // that block -- the gate is a block further out -- so it must survive mining
    // and then be removed by the sweep, not by confirmation. That is also the
    // real shape of the problem: a transaction admitted below the gate that
    // misses its last valid block. A real block is stamped from
    // GetAdjustedTime(), not the fixture constant, so "later" is clock-relative.
    const int64_t after_the_block = GetAdjustedTime() + 3600;

    const CTransaction message = grc_test::CreateSpendWithContract(
        PremineCoinbase(), coins[0].n, 200000, contract, after_the_block,
        contract.RequiredBurnAmount());

    // A child of it, to pin the recursive half: it is just as unmineable once
    // the parent can never confirm, so leaving it pooled would keep its own
    // inputs locked for exactly the same reason.
    const CTransaction child = CreateSpend(message, 0, 50000, 1, after_the_block);

    AddToMempool(message, 200000);
    AddToMempool(child, 50000);
    PutInWallet(message);

    BOOST_REQUIRE(mempool.exists(message.GetHash()));
    BOOST_REQUIRE(mempool.exists(child.GetHash()));
    BOOST_REQUIRE(!IsAbandonedInWallet(message.GetHash()));

    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);

    // Kept out by the timestamp guard, not by the gate -- so anything below is
    // the sweep and cannot be ordinary confirmation.
    BOOST_REQUIRE_MESSAGE(!Contains(block.vtx, message),
        "the MESSAGE transaction was mined, so this case cannot distinguish the "
        "sweep from ordinary confirmation");

    BOOST_CHECK_MESSAGE(!mempool.exists(message.GetHash()),
        "the MESSAGE transaction was left in the mempool after the chain reached "
        "the block before the disable height");
    BOOST_CHECK_MESSAGE(!mempool.exists(child.GetHash()),
        "the child of the MESSAGE transaction was left in the mempool");
    BOOST_CHECK_MESSAGE(IsAbandonedInWallet(message.GetHash()),
        "the wallet transaction was not abandoned, so its inputs stay locked");

    mempool.clear();
}

//!
//! The control. Same transaction, same mining, gate out of reach: nothing is
//! swept and nothing is abandoned.
//!
//! Without this the case above would pass just as well for a sweep that fired
//! unconditionally -- which would retire MESSAGE transactions on every block
//! from the day this merges.
//!
BOOST_AUTO_TEST_CASE(a_pooled_message_transaction_is_untouched_below_the_height)
{
    const TipRestorer restore_tip;
    mempool.clear();

    int mined_height = 0;
    {
        LOCK(cs_main);
        BOOST_REQUIRE(pindexBest != nullptr);
        mined_height = pindexBest->nHeight + 1;
    }

    // Identical to the case above except the gate sits one block FURTHER out, so
    // the block being connected is NOT the one before the disable height and the
    // sweep must not fire. That is what forbids a sweep running a block early;
    // with the pair, the predicate is pinned from both sides.
    grc_test::ForcedArgGuard gate("messagecontractdisableheight", ToString(mined_height + 2));

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    const int64_t after_the_block = GetAdjustedTime() + 3600;

    // A DIFFERENT premine output from the sweep case's, so the two transactions
    // never share a txid. WalletTxScope erases the sweep's abandoned entry at
    // its exit, so nothing depends on this any more; it keeps the two cases'
    // transactions distinguishable in a log.
    const GRC::Contract contract =
        GRC::MakeContract<GRC::TxMessage>(GRC::ContractAction::ADD, "stuffed");

    const CTransaction message = grc_test::CreateSpendWithContract(
        PremineCoinbase(), coins[1].n, 200000, contract, after_the_block,
        contract.RequiredBurnAmount());

    AddToMempool(message, 200000);
    PutInWallet(message);

    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);

    BOOST_REQUIRE_MESSAGE(!Contains(block.vtx, message),
        "the MESSAGE transaction was mined, so this control proves nothing about "
        "the sweep");

    // Abandonment, not pool membership, is what this asserts on. The sweep's
    // signature effect is AbandonTransaction, so an early fire is caught here
    // exactly. Pool membership is NOT safe to require: the coinstake draws from
    // the same premine outputs these fixtures spend, so the block's
    // removeConflicts() can evict this transaction for spending an outpoint the
    // kernel just took -- and which output the kernel takes depends on the
    // 16-second slot the case happens to run in. Requiring it pooled made this
    // case fail on a slower CI leg while passing here every time.
    BOOST_CHECK_MESSAGE(!IsAbandonedInWallet(message.GetHash()),
        "a MESSAGE transaction was abandoned a block before the disable height");

    mempool.clear();
}

//!
//! AcceptToMemoryPool evaluates the contract gates at the height of the block
//! the transaction would ENTER, not the tip.
//!
//! This is the one height where the two conventions disagree, so it is the only
//! place the difference can be observed: the gate is pinned at the tip's NEXT
//! height, which leaves the tip one below it. Reading the tip, the pool would
//! admit a transaction that the very next block rejects -- and the pool has no
//! way to retire it afterwards, so its inputs stay locked until a restart.
//!
//! Paired with the control below, which moves the gate one block further out and
//! requires the SAME transaction to be accepted. Without that, this case would
//! pass just as well for a transaction rejected on the fee rule, a missing burn,
//! or anything else AcceptToMemoryPool checks.
//!
BOOST_AUTO_TEST_CASE(message_contract_acceptance_is_evaluated_at_the_next_block)
{
    mempool.clear();
    grc_test::StateGuard guard;

    int next_height = 0;
    {
        LOCK(cs_main);
        BOOST_REQUIRE(pindexBest != nullptr);
        next_height = pindexBest->nHeight + 1;
    }

    gArgs.ForceSetArg("-messagecontractdisableheight", ToString(next_height));

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 1u);

    const GRC::Contract contract =
        GRC::MakeContract<GRC::TxMessage>(GRC::ContractAction::ADD, "stuffed");
    CTransaction message = grc_test::CreateSpendWithContract(
        PremineCoinbase(), coins[0].n, 200000, contract, /*tx_time=*/0,
        contract.RequiredBurnAmount());

    CValidationState state;
    LOCK(cs_main);

    BOOST_CHECK_MESSAGE(!AcceptToMemoryPool(mempool, message, state, nullptr),
        "the pool admitted a MESSAGE transaction that the next block rejects");
    BOOST_CHECK(!mempool.exists(message.GetHash()));

    mempool.clear();
}

//! The control: the same transaction, with the gate one block further out so the
//! next block still accepts MESSAGE. It must be admitted -- which is what makes
//! the rejection above attributable to the height gate and nothing else.
BOOST_AUTO_TEST_CASE(message_contract_is_accepted_while_the_next_block_still_allows_it)
{
    mempool.clear();
    grc_test::StateGuard guard;

    int next_height = 0;
    {
        LOCK(cs_main);
        BOOST_REQUIRE(pindexBest != nullptr);
        next_height = pindexBest->nHeight + 1;
    }

    gArgs.ForceSetArg("-messagecontractdisableheight", ToString(next_height + 1));

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    // A different premine output, so this does not collide with the txid the
    // case above built and left rejected.
    const GRC::Contract contract =
        GRC::MakeContract<GRC::TxMessage>(GRC::ContractAction::ADD, "stuffed");
    CTransaction message = grc_test::CreateSpendWithContract(
        PremineCoinbase(), coins[1].n, 200000, contract, /*tx_time=*/0,
        contract.RequiredBurnAmount());

    CValidationState state;
    LOCK(cs_main);

    BOOST_CHECK_MESSAGE(AcceptToMemoryPool(mempool, message, state, nullptr),
        "the pool refused a MESSAGE transaction the next block still accepts");
    BOOST_CHECK(mempool.exists(message.GetHash()));

    mempool.clear();
}

//!
//! The POOL expiry sweep, end to end through real block connection.
//!
//! IsStrandedAtHeight and the POOL_REGISTER tag/counter are covered in their own
//! suites, but nothing there connects a block: a regression in this branch's
//! height, its lookup loop, the recursive removal or the wallet abandonment would
//! still pass. Same gap the MESSAGE sweep had, and the same fix.
//!
//! Retention is forced to 1 block so the boundary is reachable on a regtest chain
//! that is a couple of blocks old, and V15 is forced on because ValidateAtHeight
//! refuses every POOL contract below it. The transaction is stamped past the block
//! being mined so the miner's timestamp guard leaves it out of the template -- it
//! has to survive mining and be removed by the sweep, not by confirmation.
//!
BOOST_AUTO_TEST_CASE(a_pooled_pool_register_is_swept_when_its_authorization_expires)
{
    const TipRestorer restore_tip;
    mempool.clear();
    grc_test::V15HeightGuard v15(0);
    grc_test::ForcedArgGuard retention("pendingpoolretention", "1");

    int authorized_at = 0;
    {
        LOCK(cs_main);
        BOOST_REQUIRE(pindexBest != nullptr);
        authorized_at = pindexBest->nHeight;
    }

    // An unclaimed builtin slot carrying a Foundation OPEN authorization. With
    // retention 1 the authorization covers heights up to authorized_at + 1, so
    // the block about to be mined puts the NEXT block past it.
    const GRC::Cpid cpid =
        GRC::Cpid::Parse(GRC::PoolRegistry::BuiltinPoolSeeds().front().cpid_hex);
    CKey operator_key;
    operator_key.MakeNewKey(false);

    uint256 prev_hash;
    {
        LOCK(cs_main);
        GRC::PoolRegistry& registry = GRC::GetPoolRegistry();
        GRC::Pool_ptr seed = registry.Try(cpid);
        BOOST_REQUIRE(seed);

        GRC::Pool entry = *seed;
        entry.m_authorized_operator_key = operator_key.GetPubKey();
        entry.m_authorization_height = authorized_at;
        registry.SeedForTests(entry);
        prev_hash = entry.m_hash;
    }

    GRC::PoolRegisterPayload payload(cpid, "grcpool.com", "https://grcpool.com/",
                                     operator_key.GetPubKey());
    BOOST_REQUIRE(payload.Sign(operator_key, GRC::ContractAction::ADD, prev_hash));
    const GRC::Contract contract = GRC::MakeContract<GRC::PoolRegisterPayload>(
        GRC::ContractAction::ADD, std::move(payload));

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 1u);

    const int64_t after_the_block = GetAdjustedTime() + 3600;
    const CTransaction pool_tx = grc_test::CreateSpendWithContract(
        PremineCoinbase(), coins[0].n, 200000, contract, after_the_block,
        contract.RequiredBurnAmount());

    AddToMempool(pool_tx, 200000);
    PutInWallet(pool_tx);
    BOOST_REQUIRE(mempool.exists(pool_tx.GetHash()));
    BOOST_REQUIRE(!IsAbandonedInWallet(pool_tx.GetHash()));

    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);

    BOOST_REQUIRE_MESSAGE(!Contains(block.vtx, pool_tx),
        "the POOL transaction was mined, so this case cannot distinguish the sweep "
        "from ordinary confirmation");

    BOOST_CHECK_MESSAGE(!mempool.exists(pool_tx.GetHash()),
        "a POOL_REGISTER whose authorization expired was left in the mempool");
    BOOST_CHECK_MESSAGE(IsAbandonedInWallet(pool_tx.GetHash()),
        "the wallet transaction was not abandoned, so its inputs stay locked");

    mempool.clear();
}

//! The control: identical, with retention long enough that the authorization
//! still covers the next block. Nothing is swept and nothing is abandoned, which
//! is what forbids a sweep that retires POOL contracts unconditionally.
BOOST_AUTO_TEST_CASE(a_pooled_pool_register_is_untouched_while_its_authorization_holds)
{
    const TipRestorer restore_tip;
    mempool.clear();
    grc_test::V15HeightGuard v15(0);
    grc_test::ForcedArgGuard retention("pendingpoolretention", "100000");

    int authorized_at = 0;
    {
        LOCK(cs_main);
        BOOST_REQUIRE(pindexBest != nullptr);
        authorized_at = pindexBest->nHeight;
    }

    const GRC::Cpid cpid =
        GRC::Cpid::Parse(GRC::PoolRegistry::BuiltinPoolSeeds().front().cpid_hex);
    CKey operator_key;
    operator_key.MakeNewKey(false);

    uint256 prev_hash;
    {
        LOCK(cs_main);
        GRC::PoolRegistry& registry = GRC::GetPoolRegistry();
        GRC::Pool_ptr seed = registry.Try(cpid);
        BOOST_REQUIRE(seed);

        GRC::Pool entry = *seed;
        entry.m_authorized_operator_key = operator_key.GetPubKey();
        entry.m_authorization_height = authorized_at;
        registry.SeedForTests(entry);
        prev_hash = entry.m_hash;
    }

    GRC::PoolRegisterPayload payload(cpid, "grcpool.com", "https://grcpool.com/",
                                     operator_key.GetPubKey());
    BOOST_REQUIRE(payload.Sign(operator_key, GRC::ContractAction::ADD, prev_hash));
    const GRC::Contract contract = GRC::MakeContract<GRC::PoolRegisterPayload>(
        GRC::ContractAction::ADD, std::move(payload));

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    // A different premine output from the sweep case's, so the two never share a
    // txid; WalletTxScope erases the sweep's entry at its exit, so this is only
    // for distinguishability in a log.
    const int64_t after_the_block = GetAdjustedTime() + 3600;
    const CTransaction pool_tx = grc_test::CreateSpendWithContract(
        PremineCoinbase(), coins[1].n, 200000, contract, after_the_block,
        contract.RequiredBurnAmount());

    AddToMempool(pool_tx, 200000);
    PutInWallet(pool_tx);

    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);
    BOOST_REQUIRE(!Contains(block.vtx, pool_tx));

    // As in the MESSAGE control: abandonment is the sweep's signature and the
    // safe thing to assert. Pool membership races the coinstake for premine
    // outputs (see above), so requiring it would make this case fail on timing
    // rather than on behaviour.
    BOOST_CHECK_MESSAGE(!IsAbandonedInWallet(pool_tx.GetHash()),
        "a POOL_REGISTER was abandoned while its authorization still held");

    mempool.clear();
}

//!
//! The stale-MRC removal, through real block connection.
//!
//! This path predates the branch and had no end-to-end coverage --
//! getstalemrcs_selects_by_anchor_block pins the pool helper, not the
//! ReorganizeChain integration that consumes it. It is added here because this
//! branch MOVED that removal to after the chain commit, and the argument for the
//! move being behaviour-preserving rests on hashBestChain not being assigned
//! until after the enclosing scope closes, so GetStaleMRCs sees the same
//! pre-connect tip at either position. That is worth a test rather than only an
//! argument.
//!
//! An MRC anchored to something other than the current head is stale and must be
//! removed when the block connects; the control anchors to the head and must
//! survive.
//!
//! Both are built WITHOUT inputs, which matters. An earlier version funded them
//! from premine outputs, and the coinstake draws from those same outputs -- so
//! the block's removeConflicts() could take the control transaction out of the
//! pool for spending an outpoint the coinstake had just consumed. Which output
//! the kernel picks depends on timestamps, so that race resolved differently per
//! environment: it passed here every run and failed on the Debian CI leg. A
//! contract-only transaction has no outpoints to conflict on and nothing the
//! miner wants, so the only thing that can remove it is the sweep under test.
//!
BOOST_AUTO_TEST_CASE(a_stale_mrc_is_removed_when_a_block_connects)
{
    const TipRestorer restore_tip;
    mempool.clear();

    uint256 head;
    {
        LOCK(cs_main);
        head = hashBestChain;
    }

    // Contract-only, no inputs and no outputs: nothing for removeConflicts() to
    // match and nothing for the miner to select. AddToMempool bypasses
    // acceptance, which is what makes that possible.
    auto make_mrc_tx = [](const uint256& anchor) {
        GRC::MRC mrc;
        mrc.m_mining_id = GRC::Cpid::Parse(GetRandHash().ToString().substr(0, 32));
        mrc.m_fee = 0;
        mrc.m_last_block_hash = anchor;

        CMutableTransaction mtx;
        mtx.nVersion = 2;
        mtx.vContracts.emplace_back(
            GRC::MakeContract<GRC::MRC>(GRC::ContractAction::ADD, mrc));
        return CTransaction(mtx);
    };

    const CTransaction stale_tx = make_mrc_tx(GetRandHash());  // not the head -> stale
    const CTransaction current_tx = make_mrc_tx(head);          // the head      -> not stale

    AddToMempool(stale_tx, 200000);
    AddToMempool(current_tx, 200000);
    BOOST_REQUIRE(mempool.exists(stale_tx.GetHash()));
    BOOST_REQUIRE(mempool.exists(current_tx.GetHash()));

    // Both go in the wallet as well, which no earlier version of this case did:
    // the removal calls EraseFromWallet and signals CT_DELETED, and with nothing
    // in the wallet EraseFromWallet simply returned false every run, so that half
    // of the path was never exercised at all.
    PutInWallet(stale_tx);
    PutInWallet(current_tx);
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE(pwalletMain->mapWallet.count(stale_tx.GetHash()) == 1);
        BOOST_REQUIRE(pwalletMain->mapWallet.count(current_tx.GetHash()) == 1);
    }

    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);

    // Neither can be mined or conflicted, so mempool membership is now an exact
    // read of what the sweep did.
    BOOST_REQUIRE_MESSAGE(!Contains(block.vtx, stale_tx), "the stale MRC was mined");
    BOOST_REQUIRE_MESSAGE(!Contains(block.vtx, current_tx), "the control MRC was mined");

    BOOST_CHECK_MESSAGE(!mempool.exists(stale_tx.GetHash()),
        "a stale MRC survived block connection");
    BOOST_CHECK_MESSAGE(mempool.exists(current_tx.GetHash()),
        "an MRC anchored to the head was removed as stale");

    // The wallet half, which the removal does through EraseFromWallet.
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_CHECK_MESSAGE(pwalletMain->mapWallet.count(stale_tx.GetHash()) == 0,
            "a stale MRC was removed from the mempool but left in the wallet");
        BOOST_CHECK_MESSAGE(pwalletMain->mapWallet.count(current_tx.GetHash()) == 1,
            "an MRC anchored to the head was erased from the wallet");
    }

    mempool.clear();
}

//!
//! A transaction paying exactly a raised -mintxfee is selected.
//!
//! -mintxfee is a floor, so a rate equal to it must qualify. At the default
//! floor no relayable transaction gets that close, so the pair is searched for
//! at a raised one: the first size and floor where a fee of exactly
//! floor * size / 1000 is a whole number of satoshi. The comparison itself is
//! FeeRate's, which fees_tests pins with an exact-floor pair that a double
//! rounds below the floor; this case checks that the miner applies it to a
//! raised floor, with a candidate exactly at it and two just under it.
//!
//! Two controls pay just under the floor and must stay out. The second has a
//! size at which floor * size / 1000 is not a whole number, so its fee (rounded
//! down) is short of the floor by less than one satoshi in total. An exact check
//! that rounded the required fee down instead of up would admit it.
//!
//! Every candidate pays at least the miner's flat absolute floor, so the rate
//! floor is the only thing that can exclude one.
//!
BOOST_AUTO_TEST_CASE(a_transaction_paying_exactly_a_raised_floor_is_selected)
{
    mempool.clear();
    MinTxFeeRestorer restore_floor;

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 3u);

    const auto found = FindExactFloor([&](CAmount f, int n) {
        return CreateSpend(PremineCoinbase(), coins[0].n, f, n);
    });

    BOOST_REQUIRE_MESSAGE(found, "no size and raised floor at which an exact-floor fee is "
                                 "a whole number of satoshi");

    const int n_outputs = found->n_outputs;
    const unsigned int size = found->size;
    const CAmount floor = found->floor;
    const CAmount fee = found->fee;

    const CTransaction exact = CreateSpend(PremineCoinbase(), coins[0].n, fee, n_outputs);
    BOOST_REQUIRE_EQUAL(TxSize(exact), size);

    // The fee is exactly the floor rate.
    BOOST_REQUIRE_EQUAL(fee * 1000, floor * (CAmount)size);
    BOOST_REQUIRE(Rate(exact, fee) == (FeeRate{floor, 1000}));
    BOOST_REQUIRE_GE(fee, GetMinFee(exact));

    // Control 1: the same shape, one satoshi under the smallest fee that meets
    // the floor at its own size. The fee is part of what is signed, and at some
    // fees the signature is a byte shorter, so the fee worked out from a
    // spend's size can give a spend of another size. For each coin, the size at
    // a placeholder fee is tried, then the size the fee worked out from it
    // gives. If neither size comes back from its own fee (the two fees give
    // each other's sizes), no fee for that coin is one satoshi under the floor
    // at its own size, and the next coin is tried. coins[0] and coins[2] are
    // left to the exact transaction and control 2.
    //
    // Which coin comes first varies from run to run, with the outputs the
    // earlier cases' blocks staked.
    CTransaction below;
    CAmount below_fee = 0;
    unsigned int below_size = 0;
    bool found_below = false;

    for (size_t i = 1; i < coins.size() && !found_below; ++i) {
        if (i == 2) continue;

        unsigned int s = TxSize(CreateSpend(PremineCoinbase(), coins[i].n, COIN, n_outputs));

        for (int attempt = 0; attempt < 2 && !found_below; ++attempt) {
            const CAmount f = (floor * s + 999) / 1000 - 1;
            const CTransaction tx = CreateSpend(PremineCoinbase(), coins[i].n, f, n_outputs);

            if (TxSize(tx) == s) {
                below = tx;
                below_fee = f;
                below_size = s;
                found_below = true;
            } else {
                BOOST_TEST_MESSAGE("control 1: coin " << coins[i].n << " is " << TxSize(tx)
                                   << " bytes at the fee worked out from " << s << " bytes");
                s = TxSize(tx);
            }
        }
    }

    BOOST_REQUIRE_MESSAGE(found_below, "no spendable coin gives control 1 a fee one satoshi "
                                       "under the floor at its own size");
    BOOST_REQUIRE_LT(below_fee * 1000, floor * (CAmount)below_size);
    BOOST_REQUIRE_GE(below_fee, GetMinFee(below));

    // Control 2: a larger size at which floor * size / 1000 has a fractional
    // part, paying that amount rounded down. Every output is the same P2PKH
    // script, so for controls with the same signature length a larger control
    // differs in size by a multiple of 34 bytes, and a floor that is a multiple
    // of 500 would make F * size a multiple of 1000 at every such size, leaving
    // no control with a fractional fee. FindExactFloor never returns a floor
    // that is a multiple of 500, which makes this control findable: F * size
    // is then a multiple of 1000 only at sizes that are multiples of
    // 1000 / gcd(F, 1000), which is 4 or more and does not divide 34, so of any
    // two consecutive sizes with the same signature length at least one has a
    // fractional fee.
    bool found_nonintegral = false;
    unsigned int nonintegral_size = 0;
    CAmount nonintegral_fee = 0;
    int nonintegral_outputs = 0;

    for (int n = n_outputs + 1; n <= n_outputs + 40 && !found_nonintegral; ++n) {
        const CTransaction probe = CreateSpend(PremineCoinbase(), coins[2].n, COIN, n);
        const unsigned int s = TxSize(probe);

        if ((floor * (CAmount)s) % 1000 == 0) continue;

        const CAmount f = floor * s / 1000;
        const CTransaction rebuilt = CreateSpend(PremineCoinbase(), coins[2].n, f, n);

        if (TxSize(rebuilt) != s) continue;

        nonintegral_outputs = n;
        nonintegral_size = s;
        nonintegral_fee = f;
        found_nonintegral = true;
    }

    BOOST_REQUIRE_MESSAGE(found_nonintegral, "no larger size at which the floor rate "
                                             "gives a fractional fee");

    const CTransaction below_nonintegral =
        CreateSpend(PremineCoinbase(), coins[2].n, nonintegral_fee, nonintegral_outputs);
    BOOST_REQUIRE_EQUAL(TxSize(below_nonintegral), nonintegral_size);
    BOOST_REQUIRE_LT(nonintegral_fee * 1000, floor * (CAmount)nonintegral_size);
    BOOST_REQUIRE_GE(nonintegral_fee, GetMinFee(below_nonintegral));

    nMinerMinTxFee = floor;

    AddToMempool(exact, fee);
    AddToMempool(below, below_fee);
    AddToMempool(below_nonintegral, nonintegral_fee);

    BOOST_TEST_MESSAGE("-mintxfee " << floor << " sat/KB; exact-floor fee " << fee
                       << " sat over " << size << " bytes");

    CAmount fees = 0;
    const std::vector<CTransaction> sel = AssembleBlock(fees);

    BOOST_CHECK(Contains(sel, exact));
    BOOST_CHECK(!Contains(sel, below));
    BOOST_CHECK(!Contains(sel, below_nonintegral));

    mempool.clear();
}

//!
//! A child paying exactly a raised -mintxfee is selected after its parent.
//!
//! A mempool transaction whose input is another mempool transaction waits as a
//! COrphan until its parent is included. It then enters the candidate queue
//! with the fee recorded on the COrphan, and that fee is what the miner
//! compares against -mintxfee. The child here pays exactly the floor, so it is
//! selected only if its real integer fee is carried through the orphan path.
//!
BOOST_AUTO_TEST_CASE(a_child_paying_exactly_a_raised_floor_is_selected_after_its_parent)
{
    mempool.clear();
    MinTxFeeRestorer restore_floor;

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 1u);

    const CAmount parent_fee = COIN / 10;
    const CTransaction parent = CreateSpend(PremineCoinbase(), coins[0].n, parent_fee, 1);

    const auto found = FindExactFloor([&](CAmount f, int n) {
        return CreateSpend(parent, 0, f, n);
    });

    BOOST_REQUIRE_MESSAGE(found, "no size and raised floor at which the child's exact-floor fee is a whole number");

    const CTransaction child = CreateSpend(parent, 0, found->fee, found->n_outputs);

    BOOST_REQUIRE_EQUAL(TxSize(child), found->size);
    BOOST_REQUIRE_EQUAL(found->fee * 1000, found->floor * (CAmount)found->size);
    BOOST_REQUIRE(Rate(child, found->fee) == (FeeRate{found->floor, 1000}));
    BOOST_REQUIRE_GE(found->fee, GetMinFee(child));
    BOOST_REQUIRE_GE(parent_fee, GetMinFee(parent));
    // Cannot fail at the floors the search can return (under 540000 sat/KB);
    // a guard only.
    BOOST_REQUIRE_GE(parent_fee * 1000, 2 * found->floor * (CAmount)TxSize(parent));

    // The child reaches the miner as a COrphan only while its parent is not
    // indexed on disk.
    BOOST_REQUIRE(child.vin[0].prevout.hash == parent.GetHash());
    {
        LOCK(cs_main);
        CTxDB txdb("r");
        CTxIndex idx;
        BOOST_REQUIRE_MESSAGE(!txdb.ReadTxIndex(parent.GetHash(), idx),
                              "parent is indexed on disk, so the child would bypass the orphan path");
    }

    nMinerMinTxFee = found->floor;

    AddToMempool(parent, parent_fee);
    AddToMempool(child, found->fee);

    BOOST_TEST_MESSAGE("-mintxfee " << found->floor << " sat/KB; child's exact-floor fee " << found->fee
                       << " sat over " << found->size << " bytes");

    CAmount fees = 0;
    const std::vector<CTransaction> sel = AssembleBlock(fees);

    BOOST_CHECK(Contains(sel, parent));
    BOOST_CHECK(Contains(sel, child));

    if (sel.size() == 2) {
        BOOST_CHECK_EQUAL(sel[0].GetHash().ToString(), parent.GetHash().ToString());
        BOOST_CHECK_EQUAL(sel[1].GetHash().ToString(), child.GetHash().ToString());
    }

    mempool.clear();
}

BOOST_AUTO_TEST_CASE(an_unconfirmed_coinstake_is_not_a_stake_candidate)
{
    // Regtest lets coinbase and coinstake outputs skip the maturity checks, but they still need a depth of 1 or more,
    // like any other output. An unconfirmed own coinstake is therefore not a candidate.
    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE(!coins.empty());
    const CTransaction coinstake = grc_test::CreateCoinstakeShaped(PremineCoinbase(), coins[0].n, 10000);
    BOOST_REQUIRE(coinstake.IsCoinStake());

    LOCK2(cs_main, pwalletMain->cs_wallet);

    CWalletTx wtx(pwalletMain, coinstake);
    wtx.fFromMe = true; // as the wallet records its own coinstakes
    CWalletDB walletdb(pwalletMain->strWalletFile);
    BOOST_REQUIRE(pwalletMain->AddToWallet(wtx, &walletdb));

    std::vector<StakeCandidate> candidates;
    GRC::MinerStatus::ErrorFlags error_flag = GRC::MinerStatus::NONE;
    int64_t balance = 0;
    BOOST_REQUIRE(pwalletMain->SelectCoinsForStaking(GetAdjustedTime(), candidates, error_flag, balance));
    BOOST_REQUIRE(!candidates.empty());

    for (const StakeCandidate& candidate : candidates) {
        BOOST_CHECK(candidate.tx->GetHash() != coinstake.GetHash());
    }
}

BOOST_AUTO_TEST_CASE(the_minimum_stake_age_runs_from_the_confirming_block)
{
    // CheckProofOfStakeV8 measures the minimum stake age from the time of the block that confirmed the staked output,
    // not from the transaction's own time, which is earlier when the transaction waited in the mempool. Record an
    // output as confirmed in the tip with a transaction time well before the tip's, then ask for candidates at times
    // between the two.
    LOCK2(cs_main, pwalletMain->cs_wallet);
    const CBlockIndex* tip = pindexBest;
    BOOST_REQUIRE(tip);

    CMutableTransaction mtx;
    mtx.nTime = tip->nTime - 1000;
    mtx.vin.emplace_back(COutPoint(uint256S("01"), 0));
    mtx.vout.emplace_back(10 * COIN, grc_test::PremineScript());
    CWalletTx wtx(pwalletMain, CTransaction(mtx));
    wtx.SetTxState(TxStateConfirmed{tip->GetBlockHash(), 1});
    const uint256 hash = wtx.GetHash();

    // The entry claims a confirmation the chain does not have, so take it out again on every exit path: the suite's
    // per-case scope keeps confirmed entries, and a later case could stake it.
    struct EraseOnExit {
        uint256 hash;
        ~EraseOnExit() { pwalletMain->EraseFromWallet(hash); }
    } erase_on_exit{hash};

    CWalletDB walletdb(pwalletMain->strWalletFile);
    BOOST_REQUIRE(pwalletMain->AddToWallet(wtx, &walletdb));

    const auto is_candidate_at = [&](int64_t spend_time) EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
        std::vector<StakeCandidate> candidates;
        GRC::MinerStatus::ErrorFlags error_flag = GRC::MinerStatus::NONE;
        int64_t balance = 0;
        pwalletMain->SelectCoinsForStaking(spend_time, candidates, error_flag, balance);
        return std::any_of(candidates.begin(), candidates.end(),
                           [&](const StakeCandidate& candidate) { return candidate.tx->GetHash() == hash; });
    };

    // nStakeMinAge is 0 on regtest, so the output may stake from its block's time on, and not before.
    BOOST_CHECK(!is_candidate_at(tip->nTime - 1));
    BOOST_CHECK(is_candidate_at(tip->nTime));
}

BOOST_AUTO_TEST_CASE(stake_candidates_carry_their_confirming_block_time)
{
    const TipRestorer restore_tip;

    // Mine one block so that the candidates come from two confirming blocks: the genesis premine outputs and the new
    // block's coinstake.
    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);

    LOCK2(cs_main, pwalletMain->cs_wallet);

    std::vector<StakeCandidate> candidates;
    GRC::MinerStatus::ErrorFlags error_flag = GRC::MinerStatus::NONE;
    int64_t balance = 0;
    BOOST_REQUIRE(pwalletMain->SelectCoinsForStaking(GetAdjustedTime(), candidates, error_flag, balance));
    BOOST_REQUIRE(!candidates.empty());

    // Validation takes the time from the header ReadStakedInput reads through the transaction index, so compare with
    // that rather than with the wallet's own record of the confirming block.
    CTxDB txdb("r");
    std::set<unsigned int> block_times;
    for (const StakeCandidate& candidate : candidates) {
        CBlockHeader header;
        CTransaction tx_prev;
        BOOST_REQUIRE(GRC::ReadStakedInput(txdb, candidate.tx->GetHash(), header, tx_prev));
        BOOST_CHECK_EQUAL(candidate.block_time, header.nTime);
        block_times.insert(candidate.block_time);
    }
    BOOST_CHECK_GE(block_times.size(), 2U);
}

//!
//! A wallet unlocked for staking only stakes. The general route to the kernel's
//! key refuses under that scope; the miner reaches it through its own access and
//! signs the coinstake and the block with it.
//!
//! The wallet is the case's own, holding the premine key, so that encrypting it
//! leaves pwalletMain, which the other cases stake from, as it was.
//!
BOOST_AUTO_TEST_CASE(coinstake_signed_under_staking_only)
{
    const TipRestorer restore_tip;

    CWallet staking;

    // The premine key and the outputs it owns, with the spent bits the chain and
    // the pool give them, all before the wallet is encrypted.
    PlantRegtestPremineKey(&staking);
    int mismatch = 0;
    CAmount in_question = 0;
    staking.FixSpentCoins(mismatch, in_question);

    const SecureString passphrase("coinstake-staking-only");
    BOOST_REQUIRE(staking.EncryptWallet(passphrase));
    BOOST_REQUIRE(staking.Unlock(passphrase, UnlockScope::StakingOnly));
    BOOST_REQUIRE(staking.IsUnlockedForStakingOnly());

    {
        CKey general;
        BOOST_REQUIRE_MESSAGE(!staking.GetKey(grc_test::PremineKey().GetPubKey().GetID(), general),
                              "the general route to the premine key is open under staking only");
    }

    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(staking, block, err), "could not stake: " << err);

    BOOST_REQUIRE(block.vtx.size() >= 2);
    const CTransaction& coinstake = block.vtx[1];
    BOOST_REQUIRE(coinstake.IsCoinStake());

    LOCK2(cs_main, staking.cs_wallet);

    BOOST_CHECK(pindexBest->GetBlockHash() == block.GetHash());
    BOOST_CHECK(CheckBlockSignature(block));

    // Every input of the coinstake carries a signature that spends the output it
    // names.
    for (unsigned int i = 0; i < coinstake.vin.size(); ++i) {
        const auto prev = staking.mapWallet.find(coinstake.vin[i].prevout.hash);
        BOOST_REQUIRE(prev != staking.mapWallet.end());
        BOOST_CHECK(VerifySignature(prev->second, coinstake, SCRIPT_VERIFY_P2SH, i, 0));
    }
}

BOOST_AUTO_TEST_CASE(stake_weight_is_the_staking_value_of_the_stake_candidates)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    std::vector<StakeCandidate> candidates;
    GRC::MinerStatus::ErrorFlags error_flag = GRC::MinerStatus::NONE;
    int64_t balance = 0;
    BOOST_REQUIRE(pwalletMain->SelectCoinsForStaking(GetAdjustedTime(), candidates, error_flag, balance));
    BOOST_REQUIRE(!candidates.empty());

    // Every candidate is a confirmed main-chain output, so its transaction is indexed. GetStakeWeight relies on this
    // instead of reading the index for each candidate.
    CTxDB txdb("r");
    uint64_t staking_value = 0;
    size_t with_remainder = 0;
    for (const StakeCandidate& candidate : candidates) {
        CTxIndex txindex;
        BOOST_CHECK(txdb.ReadTxIndex(candidate.tx->GetHash(), txindex));

        // A coin stakes with whole weight units only.
        const CAmount value = candidate.tx->vout[candidate.n].nValue;
        const CAmount staking = GRC::CalculateStakeValueV8(GRC::CalculateStakeWeightV8(value));
        staking_value += staking;
        if (staking != value) ++with_remainder;
    }
    BOOST_TEST_MESSAGE(with_remainder << " of " << candidates.size() << " candidates have a sub-unit remainder");

    BOOST_CHECK_EQUAL(GRC::GetStakeWeight(*pwalletMain), staking_value);
}

BOOST_AUTO_TEST_CASE(staking_value_counts_whole_weight_units_only)
{
    // Values with remainders below a weight unit (1250000 Halfords), which do not stake.
    CMutableTransaction mtx;
    for (const CAmount value : {CAmount{123456789}, CAmount{1249999}, CAmount{2500000}, 10 * COIN + 1}) {
        mtx.vout.emplace_back(value, grc_test::PremineScript());
    }
    const CWalletTx wtx(pwalletMain, CTransaction(mtx));

    std::vector<StakeCandidate> candidates;
    for (unsigned int n = 0; n < wtx.vout.size(); ++n) {
        candidates.push_back({&wtx, n, 0});
    }

    // 98 + 0 + 2 + 800 whole units.
    BOOST_CHECK_EQUAL(GRC::GetStakingValue(candidates), (98 + 0 + 2 + 800) * GRC::STAKE_WEIGHT_UNIT_V8);
}

namespace {

//! The balance SelectCoinsForStaking compares the reserve with, which the miner's efficiency report also uses.
int64_t StakingBalance()
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    std::vector<StakeCandidate> candidates;
    GRC::MinerStatus::ErrorFlags error_flag = GRC::MinerStatus::NONE;
    int64_t balance = 0;
    pwalletMain->SelectCoinsForStaking(GetAdjustedTime(), candidates, error_flag, balance);

    return balance;
}

//! Reorganize to \p hash with the wallet registered for the validation signals, so it hears each disconnect from
//! inside DisconnectBlock and each connect from inside ConnectBlock, as a node's wallet does.
void ReorganizeWithTheWallet(const uint256& hash)
{
    const SignalsForThisCase signals;
    BOOST_REQUIRE(ForceReorganizeToHash(hash));

    LOCK(cs_main);
    BOOST_REQUIRE(pindexBest->GetBlockHash() == hash);
}

//! A premine output the wallet does not mark spent: an earlier case may have planted a spend of one.
COutPoint UnspentPremineOutput()
{
    for (const COutPoint& coin : SpendablePremineOutputs()) {
        if (!OwnOutputSpent(coin.hash, coin.n)) return coin;
    }

    BOOST_FAIL("no premine output left that the wallet does not mark spent");
    return COutPoint();
}

//! Takes a planted wallet entry out again, with the spent mark it put on its input, however the case exits.
struct PlantedSpend {
    uint256 hash;
    COutPoint input;
    ~PlantedSpend()
    {
        LOCK2(cs_main, pwalletMain->cs_wallet);
        pwalletMain->EraseFromWallet(hash);

        const auto it = pwalletMain->mapWallet.find(input.hash);
        if (it != pwalletMain->mapWallet.end()) it->second.MarkUnspent(input.n);
    }
};

} // anonymous namespace

//!
//! An own coinstake orphaned the way a node orphans one: a block mined through the fixture, then a reorganization to
//! its parent. Its outputs cannot be spent unless a reorganization connects its block again, and the output it staked
//! is unspent again and counts through its own transaction, so the orphan must add nothing to the staking balance.
//!
//! One block serves every check, because each mined block stakes a premine output that other cases need. The case
//! ends at the parent, where the per-case wallet scope erases the orphan and frees that output again.
//!
BOOST_AUTO_TEST_CASE(an_orphaned_own_coinstake_adds_nothing_to_the_staking_balance)
{
    const TipRestorer restore_tip;
    mempool.clear();

    const int64_t balance_before_stake = StakingBalance();

    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(grc_test::CreateAndProcessBlock(block, err), "could not mine: " << err);
    BOOST_REQUIRE(block.vtx.size() > 1 && block.vtx[1].IsCoinStake());

    const CTransaction& coinstake = block.vtx[1];
    const COutPoint kernel = coinstake.vin[0].prevout;
    const uint256 block_hash = block.GetHash(true);
    const int64_t balance_with_stake = StakingBalance();

    uint256 parent;
    {
        LOCK(cs_main);
        parent = mapBlockIndex.at(block_hash)->pprev->GetBlockHash();
    }

    ReorganizeWithTheWallet(parent);

    {
        LOCK2(cs_main, pwalletMain->cs_wallet);

        // What the reorganization leaves: the coinstake inactive at depth -1 and recorded as from us, and the output
        // it staked unspent again.
        const CWalletTx& wtx = pwalletMain->mapWallet.at(coinstake.GetHash());
        BOOST_REQUIRE(wtx.state<TxStateInactive>());
        BOOST_REQUIRE_EQUAL(wtx.GetDepthInMainChain(), -1);
        BOOST_REQUIRE(wtx.fFromMe);
        BOOST_REQUIRE(!OwnOutputSpent(kernel.hash, kernel.n));
    }

    BOOST_CHECK_EQUAL(StakingBalance(), balance_before_stake);

    // A reserve of every coin the wallet holds leaves nothing to stake, whatever the orphan's outputs come to.
    {
        struct ReserveRestorer {
            int64_t saved{nReserveBalance};
            ~ReserveRestorer() { nReserveBalance = saved; }
        } restore_reserve;

        LOCK2(cs_main, pwalletMain->cs_wallet);
        nReserveBalance = balance_before_stake;

        std::vector<StakeCandidate> candidates;
        GRC::MinerStatus::ErrorFlags error_flag = GRC::MinerStatus::NONE;
        int64_t balance = 0;
        BOOST_CHECK(!pwalletMain->SelectCoinsForStaking(GetAdjustedTime(), candidates, error_flag, balance));
        BOOST_CHECK_EQUAL(balance, balance_before_stake);
        BOOST_CHECK(candidates.empty());
        BOOST_CHECK_EQUAL(GRC::GetStakeWeight(*pwalletMain), 0u);
    }

    // Another stake may spend the output the orphan staked once the orphan's block is off the chain. The staked
    // value then counts once, through the new stake, which pays the fee out of it. The new stake is recorded as
    // confirmed in the tip, which does not hold it, so it is taken out again before the chain moves.
    {
        LOCK2(cs_main, pwalletMain->cs_wallet);

        const CAmount fee = 1 * COIN;
        const CTransaction restake = grc_test::CreateCoinstakeShaped(pwalletMain->mapWallet.at(kernel.hash), kernel.n,
                                                                     fee);
        CWalletTx wtx(pwalletMain, restake);
        wtx.fFromMe = true;
        wtx.SetTxState(TxStateConfirmed{pindexBest->GetBlockHash(), 1});

        const PlantedSpend planted{restake.GetHash(), kernel};
        CWalletDB walletdb(pwalletMain->strWalletFile);
        BOOST_REQUIRE(pwalletMain->AddToWallet(wtx, &walletdb));
        BOOST_REQUIRE(OwnOutputSpent(kernel.hash, kernel.n));

        BOOST_CHECK_EQUAL(StakingBalance(), balance_before_stake - fee);
    }

    // A reorganization back to its block is the one way it returns, and its outputs count again then.
    ReorganizeWithTheWallet(block_hash);
    {
        LOCK2(cs_main, pwalletMain->cs_wallet);
        BOOST_REQUIRE(pwalletMain->mapWallet.at(coinstake.GetHash()).isConfirmed());
    }
    BOOST_CHECK_EQUAL(StakingBalance(), balance_with_stake);

    ReorganizeWithTheWallet(parent);
}

BOOST_AUTO_TEST_CASE(an_inactive_own_send_adds_nothing_to_the_staking_balance)
{
    mempool.clear();

    LOCK2(cs_main, pwalletMain->cs_wallet);

    const COutPoint coin = UnspentPremineOutput();
    const CAmount coin_value = PremineCoinbase().vout[coin.n].nValue;
    const int64_t before = StakingBalance();

    // A send of ours that another spend of the same coin conflicted out: the coin is spent, and the send's outputs
    // never will be. AreDependenciesConfirmed() refuses a transaction at depth -1, so they do not count.
    const CTransaction send = CreateSpend(PremineCoinbase(), coin.n, 150000);
    CWalletTx wtx(pwalletMain, send);
    wtx.fFromMe = true;
    wtx.SetTxState(TxStateInactive{false});

    const PlantedSpend planted{send.GetHash(), coin};
    CWalletDB walletdb(pwalletMain->strWalletFile);
    BOOST_REQUIRE(pwalletMain->AddToWallet(wtx, &walletdb));

    const CWalletTx& stored = pwalletMain->mapWallet.at(send.GetHash());
    BOOST_REQUIRE_EQUAL(stored.GetDepthInMainChain(), -1);
    BOOST_REQUIRE(!stored.AreDependenciesConfirmed());
    BOOST_REQUIRE(OwnOutputSpent(coin.hash, coin.n));

    BOOST_CHECK_EQUAL(StakingBalance(), before - coin_value);
}

BOOST_AUTO_TEST_CASE(an_own_send_in_the_mempool_still_counts_toward_the_staking_balance)
{
    mempool.clear();

    LOCK2(cs_main, pwalletMain->cs_wallet);

    const COutPoint coin = UnspentPremineOutput();
    const CAmount coin_value = PremineCoinbase().vout[coin.n].nValue;
    const CAmount fee = 150000;
    const int64_t before = StakingBalance();

    // Its output pays us, and its input is confirmed, so the change counts while it waits for a block. It carries
    // its parent, as CreateTransaction gives every send, which is what AreDependenciesConfirmed() reads.
    const CTransaction send = CreateSpend(PremineCoinbase(), coin.n, fee);
    CWalletTx wtx(pwalletMain, send);
    wtx.fFromMe = true;
    wtx.SetTxState(TxStateInMempool{});
    {
        CTxDB txdb("r");
        wtx.AddSupportingTransactions(txdb);
    }

    const PlantedSpend planted{send.GetHash(), coin};
    struct ClearPool {
        ~ClearPool() { mempool.clear(); }
    } clear_pool;

    CWalletDB walletdb(pwalletMain->strWalletFile);
    BOOST_REQUIRE(pwalletMain->AddToWallet(wtx, &walletdb));
    grc_test::AddToMempool(send, fee);

    const CWalletTx& stored = pwalletMain->mapWallet.at(send.GetHash());
    BOOST_REQUIRE_EQUAL(stored.GetDepthInMainChain(), 0);
    BOOST_REQUIRE(stored.AreDependenciesConfirmed());
    BOOST_REQUIRE(OwnOutputSpent(coin.hash, coin.n));

    BOOST_CHECK_EQUAL(StakingBalance(), before - coin_value + (coin_value - fee));
}

//!
//! An inactive coinbase or coinstake is valid only in its own block, which a reorganization back to it checks again,
//! so the resend pass passes over it rather than revalidating it as a loose transaction. Each transaction planted here
//! carries a malformed beacon payload that revalidation refuses, so a pass that revalidated one would erase it: the
//! inactive coinstake and coinbase must stay, and a coinstake that is not inactive is still revalidated and erased.
//!
BOOST_AUTO_TEST_CASE(the_resend_pass_passes_over_inactive_coinbases_and_coinstakes)
{
    mempool.clear();

    struct ClearPool {
        ~ClearPool() { mempool.clear(); }
    } clear_pool;

    std::vector<std::pair<uint256, ChangeType>> seen;
    boost::signals2::scoped_connection watch = pwalletMain->NotifyTransactionChanged.connect(
        [&seen](CWallet*, const uint256& hash, ChangeType status) { seen.emplace_back(hash, status); });

    // Restores the VERBOSE category and removes the callback on every exit path.
    struct SummaryCapture {
        std::vector<std::string> lines;
        const bool was_enabled{LogInstance().WillLogCategory(BCLog::LogFlags::VERBOSE)};
        std::list<std::function<void(const std::string&)>>::iterator it{
            LogInstance().PushBackCallback([this](const std::string& s) {
                if (s.find("ResendWalletTransactions: ") != std::string::npos
                    && s.find(" transactions relayed") != std::string::npos) {
                    lines.push_back(s);
                }
            })};
        ~SummaryCapture()
        {
            LogInstance().DeleteCallback(it);
            if (was_enabled) LogInstance().EnableCategory(BCLog::LogFlags::VERBOSE);
            else LogInstance().DisableCategory(BCLog::LogFlags::VERBOSE);
        }
    } capture;

    const GRC::Contract contract = GRC::MakeContract<GRC::BeaconPayload>(GRC::ContractAction::ADD);

    const auto coinstake_with_contract = [&](const COutPoint& coin) {
        CMutableTransaction mtx(grc_test::CreateCoinstakeShaped(PremineCoinbase(), coin.n, 10000));
        mtx.vContracts.push_back(contract);
        const CTransaction tx(mtx);
        BOOST_REQUIRE(tx.IsCoinStake());
        return tx;
    };

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

    std::vector<COutPoint> free_coins;
    {
        LOCK(pwalletMain->cs_wallet);

        // Nothing inactive of this kind is in the wallet yet, so the summary must count exactly the two below.
        for (const auto& item : pwalletMain->mapWallet) {
            const CWalletTx& wtx = item.second;
            BOOST_REQUIRE_MESSAGE(!(wtx.state<TxStateInactive>() && (wtx.IsCoinBase() || wtx.IsCoinStake())),
                                  "an inactive coinbase or coinstake is already in the wallet: " << item.first.GetHex());
        }

        for (const COutPoint& coin : SpendablePremineOutputs()) {
            if (!OwnOutputSpent(coin.hash, coin.n)) free_coins.push_back(coin);
        }
        BOOST_REQUIRE_GE(free_coins.size(), 2u);
    }

    const CTransaction coinstake = coinstake_with_contract(free_coins[0]);
    const CTransaction pooled_coinstake = coinstake_with_contract(free_coins[1]);

    const CTransaction coinbase = [&] {
        CMutableTransaction mtx;
        mtx.nTime = static_cast<unsigned int>(grc_test::FixtureTxTime());
        mtx.vin.resize(1);
        mtx.vin[0].prevout.SetNull();
        mtx.vin[0].scriptSig = CScript() << 1 << 2;
        mtx.vout.emplace_back(1 * COIN, grc_test::PremineScript());
        mtx.vContracts.push_back(contract);
        return CTransaction(mtx);
    }();
    BOOST_REQUIRE(coinbase.IsCoinBase());

    struct EraseOnExit {
        uint256 hash;
        ~EraseOnExit() { pwalletMain->EraseFromWallet(hash); }
    };

    const PlantedSpend planted_coinstake{coinstake.GetHash(), free_coins[0]};
    const PlantedSpend planted_pooled_coinstake{pooled_coinstake.GetHash(), free_coins[1]};
    const EraseOnExit erase_coinbase{coinbase.GetHash()};

    {
        LOCK(pwalletMain->cs_wallet);

        CWalletDB walletdb(pwalletMain->strWalletFile);
        CTxDB txdb("r");

        // Inactive, at depth -1, and refused by revalidation.
        for (const CTransaction& tx : {coinstake, coinbase}) {
            CWalletTx wtx(pwalletMain, tx);
            wtx.fFromMe = true;
            wtx.SetTxState(TxStateInactive{false});
            BOOST_REQUIRE(pwalletMain->AddToWallet(wtx, &walletdb));

            CWalletTx& stored = pwalletMain->mapWallet.at(tx.GetHash());
            BOOST_REQUIRE_EQUAL(stored.GetDepthInMainChain(), -1);
            BOOST_REQUIRE(stored.RevalidateTransaction(txdb) == CWalletTx::RevalidateResult::INVALID);
        }

        // Tagged in-mempool but not pooled: at depth -1 and refused by revalidation too, but not inactive.
        CWalletTx wtx(pwalletMain, pooled_coinstake);
        wtx.fFromMe = true;
        wtx.SetTxState(TxStateInMempool{});
        BOOST_REQUIRE(pwalletMain->AddToWallet(wtx, &walletdb));

        CWalletTx& stored = pwalletMain->mapWallet.at(pooled_coinstake.GetHash());
        BOOST_REQUIRE(!stored.state<TxStateInactive>());
        BOOST_REQUIRE_EQUAL(stored.GetDepthInMainChain(), -1);
        BOOST_REQUIRE(stored.RevalidateTransaction(txdb) == CWalletTx::RevalidateResult::INVALID);
    }

    LogInstance().EnableCategory(BCLog::LogFlags::VERBOSE);
    const size_t seen_before = seen.size();
    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);

    BOOST_CHECK(InWallet(coinstake.GetHash()));
    BOOST_CHECK(InWallet(coinbase.GetHash()));
    BOOST_CHECK_EQUAL(CountNotices(seen, seen_before, coinstake.GetHash(), CT_DELETED), 0);
    BOOST_CHECK_EQUAL(CountNotices(seen, seen_before, coinbase.GetHash(), CT_DELETED), 0);

    BOOST_CHECK(!InWallet(pooled_coinstake.GetHash()));
    BOOST_CHECK_EQUAL(CountNotices(seen, seen_before, pooled_coinstake.GetHash(), CT_DELETED), 1);

    BOOST_REQUIRE_EQUAL(capture.lines.size(), 1u);
    BOOST_CHECK_MESSAGE(capture.lines[0].find(" 2 inactive coinbase or coinstake transactions passed over")
                            != std::string::npos,
                        capture.lines[0]);
}

BOOST_AUTO_TEST_CASE(kernel_detail_is_logged_only_under_the_miner_category)
{
    const TipRestorer restore_tip;

    // Restores the MINER category and removes the callback on every exit path.
    struct MinerLogCapture {
        std::vector<std::string> lines;
        const bool was_enabled{LogInstance().WillLogCategory(BCLog::LogFlags::MINER)};
        std::list<std::function<void(const std::string&)>>::iterator it{
            LogInstance().PushBackCallback([this](const std::string& s) {
                if (s.find("CreateCoinStake: V") != std::string::npos) lines.push_back(s);
            })};
        ~MinerLogCapture()
        {
            LogInstance().DeleteCallback(it);
            if (was_enabled) LogInstance().EnableCategory(BCLog::LogFlags::MINER);
            else LogInstance().DisableCategory(BCLog::LogFlags::MINER);
        }
    } capture;

    CBlock block;
    std::string err;

    LogInstance().DisableCategory(BCLog::LogFlags::MINER);
    BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);
    BOOST_CHECK(capture.lines.empty());

    LogInstance().EnableCategory(BCLog::LogFlags::MINER);
    BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);
    BOOST_REQUIRE(!capture.lines.empty());
    BOOST_CHECK(capture.lines.back().find(" Diff ") != std::string::npos);
}

namespace {

//! Mine one block and return the hash of its coinstake, which the miner status then has cached.
uint256 MineStake()
{
    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);
    BOOST_REQUIRE(block.vtx.size() > 1 && block.vtx[1].IsCoinStake());

    return block.vtx[1].GetHash();
}

//! The hash of the stake the miner status reports as the wallet's last one, or null when it reports none.
uint256 LastStakeHash()
{
    const std::optional<CWalletTx> stake = g_miner_status.GetLastStake(*pwalletMain);

    return stake ? stake->GetHash() : uint256();
}

//! Undoes what a last-stake case changes, however the case exits: puts back each wallet state the case replaced, then
//! clears the cached stake. Declare it after the case's TipRestorer, whose disconnects have to find the
//! coinstakes confirmed. An entry that a case added itself is unconfirmed again after it, so the per-case WalletTxScope
//! erases it.
struct LastStakeScope {
    std::map<uint256, TxState> m_replaced;

    //! Give a confirmed entry the state CWallet::BlockDisconnected gives a coinstake.
    void MarkInactive(const uint256& hash)
    {
        LOCK2(cs_main, pwalletMain->cs_wallet);
        CWalletTx& wtx = pwalletMain->mapWallet.at(hash);
        BOOST_REQUIRE(wtx.isConfirmed());

        m_replaced.emplace(hash, wtx.GetState());
        wtx.SetTxState(TxStateInactive{false});
    }

    //! Mark an unconfirmed entry confirmed in the given block, which need not be in the main chain.
    void MarkConfirmed(const uint256& hash, const uint256& block_hash)
    {
        LOCK2(cs_main, pwalletMain->cs_wallet);
        CWalletTx& wtx = pwalletMain->mapWallet.at(hash);
        BOOST_REQUIRE(!wtx.isConfirmed());

        m_replaced.emplace(hash, wtx.GetState());
        wtx.SetTxState(TxStateConfirmed{block_hash, 1});
    }

    void PutBack(const uint256& hash)
    {
        LOCK2(cs_main, pwalletMain->cs_wallet);
        pwalletMain->mapWallet.at(hash).SetTxState(m_replaced.at(hash));
        m_replaced.erase(hash);
    }

    ~LastStakeScope()
    {
        {
            LOCK2(cs_main, pwalletMain->cs_wallet);

            for (const auto& entry : m_replaced) {
                const auto it = pwalletMain->mapWallet.find(entry.first);
                if (it != pwalletMain->mapWallet.end()) it->second.SetTxState(entry.second);
            }
        }

        g_miner_status.ClearLastStake();
    }
};

} // anonymous namespace

//!
//! With no stake cached, as after a restart, the last stake is found although the wallet's first entry is a payment
//! newer than it. The wallet orders its entries by hash, so which transaction comes first is chance; the case makes
//! it the payment by trying lock times until the hash sorts first.
//!
BOOST_AUTO_TEST_CASE(last_stake_scan_skips_a_newer_payment_that_sorts_first)
{
    const TipRestorer restore_tip;
    mempool.clear();
    g_miner_status.ClearLastStake();
    LastStakeScope scope;

    const uint256 stake = MineStake();

    {
        LOCK2(cs_main, pwalletMain->cs_wallet);

        const unsigned int stake_time = pwalletMain->mapWallet.at(stake).nTime;
        const uint256 first = pwalletMain->mapWallet.cbegin()->first;

        CMutableTransaction mtx;
        mtx.nTime = stake_time + 1;
        mtx.vin.emplace_back(COutPoint(uint256S("01"), 0));
        mtx.vout.emplace_back(1 * COIN, grc_test::PremineScript());

        while (!(mtx.GetHash() < first) && mtx.nLockTime < 1000000) ++mtx.nLockTime;

        const CWalletTx payment(pwalletMain, CTransaction(mtx));
        CWalletDB walletdb(pwalletMain->strWalletFile);
        BOOST_REQUIRE(pwalletMain->AddToWallet(payment, &walletdb));

        const auto front = pwalletMain->mapWallet.cbegin();
        BOOST_REQUIRE_MESSAGE(front->first == payment.GetHash(), "no lock time tried makes the payment sort first");
        BOOST_REQUIRE(!front->second.IsCoinStake());
        BOOST_REQUIRE_GT(front->second.nTime, stake_time);
    }

    g_miner_status.ClearLastStake();
    BOOST_CHECK_EQUAL(LastStakeHash().ToString(), stake.ToString());
}

//!
//! When the block of the cached stake is disconnected, the last stake is the newest one still in the chain, or none.
//! The cached hash is kept meanwhile, so the stake is the last one again once its block is connected again.
//!
BOOST_AUTO_TEST_CASE(last_stake_falls_back_when_the_cached_stake_is_disconnected)
{
    const TipRestorer restore_tip;
    mempool.clear();
    g_miner_status.ClearLastStake();
    LastStakeScope scope;

    const uint256 older = MineStake();
    const uint256 newer = MineStake();
    BOOST_REQUIRE_EQUAL(LastStakeHash().ToString(), newer.ToString());

    scope.MarkInactive(newer);
    BOOST_CHECK_EQUAL(LastStakeHash().ToString(), older.ToString());

    scope.MarkInactive(older);
    BOOST_CHECK_EQUAL(LastStakeHash().ToString(), uint256().ToString());

    scope.PutBack(older);
    scope.PutBack(newer);
    BOOST_CHECK_EQUAL(LastStakeHash().ToString(), newer.ToString());
}

//!
//! With no stake cached, the scan finds the newest of several stakes, and none when no stake is in the chain.
//!
BOOST_AUTO_TEST_CASE(last_stake_is_the_newest_of_several)
{
    const TipRestorer restore_tip;
    mempool.clear();
    g_miner_status.ClearLastStake();
    LastStakeScope scope;

    MineStake();
    const uint256 newest = MineStake();

    g_miner_status.ClearLastStake();
    BOOST_CHECK_EQUAL(LastStakeHash().ToString(), newest.ToString());

    std::vector<uint256> stakes;
    {
        LOCK2(cs_main, pwalletMain->cs_wallet);

        for (const auto& entry : pwalletMain->mapWallet) {
            if (entry.second.isConfirmed() && entry.second.IsCoinStake()) stakes.push_back(entry.first);
        }
    }
    BOOST_REQUIRE_GE(stakes.size(), 2u);

    for (const uint256& hash : stakes) scope.MarkInactive(hash);

    // The scan above cached the stake it found.
    g_miner_status.ClearLastStake();
    BOOST_CHECK_EQUAL(LastStakeHash().ToString(), uint256().ToString());
}

//!
//! A cached stake that is still confirmed is the answer, although the wallet holds a newer confirmed one.
//!
BOOST_AUTO_TEST_CASE(last_stake_is_the_cached_one_while_it_is_confirmed)
{
    const TipRestorer restore_tip;
    mempool.clear();
    g_miner_status.ClearLastStake();
    LastStakeScope scope;

    const uint256 older = MineStake();
    const uint256 newer = MineStake();

    {
        LOCK2(cs_main, pwalletMain->cs_wallet);

        const CWalletTx& newer_stake = pwalletMain->mapWallet.at(newer);
        BOOST_REQUIRE_GT(newer_stake.nTime, pwalletMain->mapWallet.at(older).nTime);
        BOOST_REQUIRE_GT(newer_stake.GetDepthInMainChain(), 0);
    }

    g_miner_status.UpdateLastStake(older);
    BOOST_CHECK_EQUAL(LastStakeHash().ToString(), older.ToString());
}

//!
//! When the wallet does not hold the cached stake, a call scans for the newest confirmed one and leaves the cached hash
//! alone. The first two answers are the older stake, because the newer one is not confirmed then. The last answer is
//! the newer stake, confirmed again: had an earlier call cached the older one, that would still be the answer.
//!
BOOST_AUTO_TEST_CASE(last_stake_is_scanned_for_when_the_wallet_lacks_the_cached_one)
{
    const TipRestorer restore_tip;
    mempool.clear();
    g_miner_status.ClearLastStake();
    LastStakeScope scope;

    const uint256 older = MineStake();
    const uint256 newer = MineStake();

    const uint256 missing = uint256S("02");
    BOOST_REQUIRE(!InWallet(missing));
    g_miner_status.UpdateLastStake(missing);

    scope.MarkInactive(newer);
    BOOST_CHECK_EQUAL(LastStakeHash().ToString(), older.ToString());
    BOOST_CHECK_EQUAL(LastStakeHash().ToString(), older.ToString());

    scope.PutBack(newer);
    BOOST_CHECK_EQUAL(LastStakeHash().ToString(), newer.ToString());
}

//!
//! A stake the wallet still calls confirmed, in a block that is no longer in the main chain, is not the last stake,
//! whether it is cached or the scan meets it.
//!
BOOST_AUTO_TEST_CASE(last_stake_is_not_one_confirmed_off_the_main_chain)
{
    const TipRestorer restore_tip;
    mempool.clear();
    g_miner_status.ClearLastStake();
    LastStakeScope scope;

    const uint256 older = MineStake();
    const uint256 parent = WITH_LOCK(cs_main, return hashBestChain);
    const uint256 newer = MineStake();
    const uint256 orphaned_block = WITH_LOCK(cs_main, return hashBestChain);

    ReorganizeWithTheWallet(parent);
    scope.MarkConfirmed(newer, orphaned_block);

    {
        LOCK2(cs_main, pwalletMain->cs_wallet);

        BOOST_REQUIRE(mapBlockIndex.count(orphaned_block) == 1);
        BOOST_REQUIRE_LE(pwalletMain->mapWallet.at(newer).GetDepthInMainChain(), 0);
        BOOST_REQUIRE_GT(pwalletMain->mapWallet.at(older).GetDepthInMainChain(), 0);
    }

    // Mining the newer stake cached it.
    const uint256 answer_when_cached = LastStakeHash();
    BOOST_CHECK_EQUAL(answer_when_cached.ToString(), older.ToString());

    g_miner_status.ClearLastStake();
    const uint256 answer_of_scan = LastStakeHash();
    BOOST_CHECK_EQUAL(answer_of_scan.ToString(), older.ToString());
}

//!
//! A confirmed payment made by this wallet is not a stake, so the last stake is still the older coinstake. The block
//! that confirms the payment brings a stake of its own, newer than both, which the case marks not confirmed.
//!
BOOST_AUTO_TEST_CASE(last_stake_is_not_a_newer_confirmed_payment)
{
    const TipRestorer restore_tip;
    mempool.clear();
    g_miner_status.ClearLastStake();
    LastStakeScope scope;

    const uint256 older = MineStake();
    const unsigned int older_time = WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->mapWallet.at(older).nTime);

    const COutPoint coin = UnspentPremineOutput();
    CTransaction payment = CreateSpend(PremineCoinbase(), coin.n, 480000, 1, older_time + 1);

    {
        const SignalsForThisCase signals;
        LOCK(cs_main);

        CValidationState state;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, payment, state, nullptr),
                              "payment rejected: " + state.GetRejectReason());
    }

    scope.MarkInactive(MineStake());

    {
        LOCK2(cs_main, pwalletMain->cs_wallet);

        const CWalletTx& entry = pwalletMain->mapWallet.at(payment.GetHash());
        BOOST_REQUIRE(!entry.IsCoinStake());
        BOOST_REQUIRE(entry.IsFromMe());
        BOOST_REQUIRE_GT(entry.GetDepthInMainChain(), 0);
        BOOST_REQUIRE_GT(entry.nTime, older_time);
    }

    g_miner_status.ClearLastStake();
    BOOST_CHECK_EQUAL(LastStakeHash().ToString(), older.ToString());
}

//!
//! A confirmed coinstake that pays this wallet but spends nothing of its own is another staker's, so the last stake is
//! still this wallet's older one. The chain here has no other staker: the case adds the coinstake to the wallet itself
//! and marks it confirmed in the tip, which does not hold it. It gives the entry a hash that does not sort first in
//! the wallet, so that the answer does not depend on where the scan starts.
//!
BOOST_AUTO_TEST_CASE(last_stake_is_not_a_newer_coinstake_of_another_staker)
{
    const TipRestorer restore_tip;
    mempool.clear();
    g_miner_status.ClearLastStake();
    LastStakeScope scope;

    const uint256 own = MineStake();
    const uint256 tip = WITH_LOCK(cs_main, return hashBestChain);
    uint256 foreign;

    {
        LOCK2(cs_main, pwalletMain->cs_wallet);

        CMutableTransaction mtx;
        mtx.nTime = pwalletMain->mapWallet.at(own).nTime + 1;
        mtx.vin.emplace_back(COutPoint(uint256S("01"), 0));
        mtx.vout.resize(2);
        mtx.vout[0].SetEmpty();
        mtx.vout[1] = CTxOut(1 * COIN, grc_test::PremineScript());

        while (mtx.GetHash() < pwalletMain->mapWallet.cbegin()->first) ++mtx.nLockTime;
        foreign = mtx.GetHash();

        CWalletDB walletdb(pwalletMain->strWalletFile);
        BOOST_REQUIRE(pwalletMain->AddToWallet(CWalletTx(pwalletMain, CTransaction(mtx)), &walletdb));
    }

    scope.MarkConfirmed(foreign, tip);

    {
        LOCK2(cs_main, pwalletMain->cs_wallet);

        const CWalletTx& entry = pwalletMain->mapWallet.at(foreign);
        BOOST_REQUIRE(entry.IsCoinStake());
        BOOST_REQUIRE(!entry.IsFromMe());
        BOOST_REQUIRE_GT(entry.GetDepthInMainChain(), 0);
        BOOST_REQUIRE_GT(entry.nTime, pwalletMain->mapWallet.at(own).nTime);
    }

    g_miner_status.ClearLastStake();
    BOOST_CHECK_EQUAL(LastStakeHash().ToString(), own.ToString());
}

namespace {

using sigsection_test::OwnerKey;
using sigsection_test::SignSection;
using sigsection_test::TwoPartScript;

//! A spend of a premine output to an owner's two-part address, and a version 3 spend of that coin whose
//! signature section holds the owner's entry.
struct SectionSpend {
    CTransaction parent;
    CAmount parent_fee{0};
    CTransaction child;
    CAmount child_fee{0};
};

//! Build a SectionSpend on premine output `index`. The child pays `child_fee` and is signed for `height`.
//! The parent pays one coin, which puts its rate above the child's whatever the child pays here.
SectionSpend MakeSectionSpend(size_t index, const OwnerKey& owner, CAmount child_fee, int height)
{
    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_MESSAGE(index < coins.size(), "not enough spendable premine outputs");

    SectionSpend spend;
    spend.parent_fee = COIN;
    spend.parent = grc_test::CreateSpendToScript(PremineCoinbase(), coins[index].n, spend.parent_fee,
                                                 TwoPartScript(owner), 1);

    CMutableTransaction child;
    child.nTime = spend.parent.nTime;
    child.vin.resize(1);
    child.vin[0].prevout = COutPoint(spend.parent.GetHash(), 0);
    child.vout.resize(1);
    child.vout[0].nValue = spend.parent.vout[0].nValue - child_fee;
    child.vout[0].scriptPubKey = grc_test::PremineScript();

    SignSection(child, {spend.parent.vout[0]}, owner, {0}, height);

    spend.child = CTransaction(child);
    spend.child_fee = child_fee;

    BOOST_REQUIRE(Rate(spend.parent, spend.parent_fee) > Rate(spend.child, spend.child_fee));

    return spend;
}

//! The height of the next block.
int NextHeight()
{
    LOCK(cs_main);
    return nBestHeight + 1;
}

} // anonymous namespace

//!
//! The bytes of signature sections the miner takes into one block are its setting, 2,000,000 where none is
//! given, held to what a block may carry.
//!
BOOST_AUTO_TEST_CASE(the_sections_the_miner_takes_are_bounded_by_its_setting_and_by_the_blocks_bound)
{
    BOOST_CHECK_EQUAL(DEFAULT_BLOCK_MAX_SIGSECTION_SIZE, 2000000u);
    BOOST_CHECK_EQUAL(MAX_BLOCK_SIGSECTION_SIZE, 8000000u);

    BOOST_REQUIRE(!gArgs.IsArgSet("-blockmaxsigsectionsize"));
    BOOST_CHECK_EQUAL(BlockMaxSigSectionSize(gArgs), 2000000u);

    const std::vector<std::pair<std::string, unsigned int>> settings = {
        {"0", 0u},
        {"1", 1u},
        {"1999999", 1999999u},
        {"3000000", 3000000u},
        {"8000000", 8000000u},
        {"8000001", 8000000u},
        {"4294967296", 8000000u},
        {"-1", 0u},
    };

    for (const auto& [value, expected] : settings) {
        const grc_test::ForcedArgGuard setting("blockmaxsigsectionsize", value);

        BOOST_CHECK_MESSAGE(BlockMaxSigSectionSize(gArgs) == expected,
                            "-blockmaxsigsectionsize=" << value << " gives " << BlockMaxSigSectionSize(gArgs));
    }
}

//!
//! From block version 16 the miner measures a candidate for the body without its signature section, as
//! CheckBlock() measures the block. With -blockmaxsize at 5,000 a transaction of some 5,300 bytes and no
//! section does not fit, and one of some 8,100 bytes does, because all but a hundred or so of them are its
//! section. The fees collected are those of the transactions taken.
//!
BOOST_AUTO_TEST_CASE(from_v16_the_miner_measures_a_candidate_for_the_body_without_its_section)
{
    mempool.clear();

    const int gate = NextHeight();
    const grc_test::V15HeightGuard v15(0);
    const grc_test::ForcedArgGuard v16("blockv16height", ToString(gate));
    const grc_test::ForcedArgGuard max_size("blockmaxsize", "5000");

    const OwnerKey owner(0x71);
    const SectionSpend spend = MakeSectionSpend(0, owner, 2 * COIN, gate);
    const SectionSpend second = MakeSectionSpend(2, owner, 2 * COIN, gate);

    CAmount plain_fee = 0;
    const CTransaction plain = MakeCandidate(1, 150, 800, plain_fee);

    BOOST_REQUIRE_GT(TxSize(plain), 5000u);
    BOOST_REQUIRE_GT(TxSize(spend.child), TxSize(plain));
    BOOST_REQUIRE_LT(TxSize(spend.child) - GetSigSectionSize(spend.child), 200u);

    AddToMempool(spend.parent, spend.parent_fee);
    AddToMempool(spend.child, spend.child_fee);
    AddToMempool(second.parent, second.parent_fee);
    AddToMempool(second.child, second.child_fee);
    AddToMempool(plain, plain_fee);

    CAmount fees = 0;
    const std::vector<CTransaction> selected = AssembleBlock(fees);

    // Each spend is larger whole than the body's bound. Both are taken: what the body has taken so far is
    // counted in base parts too, so the first leaves room for the second.
    BOOST_CHECK(Contains(selected, spend.parent));
    BOOST_CHECK(Contains(selected, spend.child));
    BOOST_CHECK(Contains(selected, second.parent));
    BOOST_CHECK(Contains(selected, second.child));
    BOOST_CHECK(!Contains(selected, plain));
    BOOST_CHECK_EQUAL(fees, spend.parent_fee + spend.child_fee + second.parent_fee + second.child_fee);

    mempool.clear();
}

//!
//! From block version 16 the miner takes signature sections up to its bound and no further, and goes on
//! to the candidates after one that does not fit. Two transactions with a section of the same size are
//! pooled: at one byte under twice that size only the one that pays more is taken, at twice that size and
//! with no setting both are, and at nothing neither is. The transactions with no section are taken each
//! time.
//!
BOOST_AUTO_TEST_CASE(from_v16_the_miner_takes_sections_up_to_its_bound)
{
    mempool.clear();

    const int gate = NextHeight();
    const grc_test::V15HeightGuard v15(0);
    const grc_test::ForcedArgGuard v16("blockv16height", ToString(gate));

    const OwnerKey owner(0x72);
    const SectionSpend first = MakeSectionSpend(0, owner, 3 * COIN, gate);
    const SectionSpend second = MakeSectionSpend(1, owner, 2 * COIN, gate);

    CAmount plain_fee = 0;
    const CTransaction plain = MakeCandidate(2, 1, 700, plain_fee);

    const unsigned int section_size = GetSigSectionSize(first.child);

    BOOST_REQUIRE_GT(section_size, 7856u);
    BOOST_REQUIRE_EQUAL(GetSigSectionSize(second.child), section_size);
    BOOST_REQUIRE(Rate(first.child, first.child_fee) > Rate(second.child, second.child_fee));
    BOOST_REQUIRE(Rate(second.child, second.child_fee) > Rate(plain, plain_fee));

    AddToMempool(first.parent, first.parent_fee);
    AddToMempool(first.child, first.child_fee);
    AddToMempool(second.parent, second.parent_fee);
    AddToMempool(second.child, second.child_fee);
    AddToMempool(plain, plain_fee);

    const CAmount without_sections = first.parent_fee + second.parent_fee + plain_fee;

    struct Expected {
        std::optional<std::string> setting;
        bool first;
        bool second;
    };

    const std::vector<Expected> cases = {
        {ToString(2 * section_size - 1), true, false},
        {ToString(2 * section_size), true, true},
        {ToString(section_size), true, false},
        {ToString(section_size - 1), false, false},
        {"0", false, false},
        {std::nullopt, true, true},
    };

    for (const Expected& expected : cases) {
        std::optional<grc_test::ForcedArgGuard> setting;
        if (expected.setting) setting.emplace("blockmaxsigsectionsize", *expected.setting);

        const std::string label = expected.setting ? *expected.setting : "no setting";

        CAmount fees = 0;
        const std::vector<CTransaction> selected = AssembleBlock(fees);

        BOOST_CHECK_MESSAGE(Contains(selected, first.child) == expected.first, "the first, at " << label);
        BOOST_CHECK_MESSAGE(Contains(selected, second.child) == expected.second, "the second, at " << label);
        BOOST_CHECK_MESSAGE(Contains(selected, first.parent) && Contains(selected, second.parent)
                            && Contains(selected, plain), "a transaction with no section, at " << label);
        BOOST_CHECK_MESSAGE(fees == without_sections + (expected.first ? first.child_fee : 0)
                                    + (expected.second ? second.child_fee : 0), "the fees, at " << label);
    }

    mempool.clear();
}

//!
//! The miner judges a candidate's form as CheckBlock() does, by the version of the block it builds. The
//! pool takes a transaction by the height it would enter at, so after a reorganization to below the
//! version 16 height it can hold a transaction with a signature section while blocks below version 16
//! are built. Such a block would be refused with the section in it, so the miner leaves the transaction
//! out. A version 3 transaction with no section is nothing new there and is taken. In a block of version
//! 16 it is the other way round for that one: version 3 goes with a section, so it is left out.
//!
//! The transaction with a section spends a coin of an ordinary key by an input script, which is all that
//! is judged below version 16. From version 16 the input connection refuses it, as a section that serves
//! no input.
//!
BOOST_AUTO_TEST_CASE(the_miner_takes_no_transaction_whose_form_the_blocks_version_refuses)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 3u);

    const auto version_3 = [&](const size_t index, const CAmount fee, const bool with_section) {
        CMutableTransaction mtx(CreateSpend(PremineCoinbase(), coins[index].n, fee, 1));

        mtx.nVersion = 3;
        if (with_section) mtx.sig_section.emplace();

        BOOST_REQUIRE(SignSignature(grc_test::PremineKeystore(), PremineCoinbase(), mtx, 0));

        return CTransaction(mtx);
    };

    const CTransaction with_section = version_3(0, 3 * COIN, true);
    const CTransaction no_section = version_3(1, 2 * COIN, false);

    CAmount plain_fee = 0;
    const CTransaction plain = MakeCandidate(2, 1, 700, plain_fee);

    BOOST_REQUIRE(with_section.sig_section.has_value());
    BOOST_REQUIRE(!no_section.sig_section.has_value());

    AddToMempool(with_section, 3 * COIN);
    AddToMempool(no_section, 2 * COIN);
    AddToMempool(plain, plain_fee);

    {
        BOOST_REQUIRE(!IsV16Enabled(NextHeight()));

        CAmount fees = 0;
        const std::vector<CTransaction> selected = AssembleBlock(fees);

        BOOST_CHECK(!Contains(selected, with_section));
        BOOST_CHECK(Contains(selected, no_section));
        BOOST_CHECK(Contains(selected, plain));
        BOOST_CHECK_EQUAL(fees, 2 * COIN + plain_fee);
    }

    {
        const grc_test::V15HeightGuard v15(0);
        const grc_test::ForcedArgGuard v16("blockv16height", ToString(NextHeight()));

        CAmount fees = 0;
        const std::vector<CTransaction> selected = AssembleBlock(fees);

        BOOST_CHECK(!Contains(selected, with_section));
        BOOST_CHECK(!Contains(selected, no_section));
        BOOST_CHECK(Contains(selected, plain));
        BOOST_CHECK_EQUAL(fees, plain_fee);
    }

    mempool.clear();
}

//!
//! Built equals judged: a block of version 16 that the miner builds with a spend by a signature section
//! in it is accepted and connected. Both transactions enter the pool the way a peer's would, the block is
//! staked from the pool, and the chain takes it.
//!
BOOST_AUTO_TEST_CASE(from_v16_a_block_the_miner_builds_with_a_signature_section_is_accepted)
{
    mempool.clear();

    const int gate = NextHeight();
    const grc_test::V15HeightGuard v15(0);
    const grc_test::ForcedArgGuard v16("blockv16height", ToString(gate));

    const uint256 tip_before = WITH_LOCK(cs_main, return hashBestChain);

    const OwnerKey owner(0x73);
    const SectionSpend spend = MakeSectionSpend(0, owner, 2 * COIN, gate);

    CAmount plain_fee = 0;
    const CTransaction plain = MakeCandidate(1, 1, 700, plain_fee);

    BOOST_REQUIRE(Rate(spend.child, spend.child_fee) > Rate(plain, plain_fee));

    {
        const SignalsForThisCase signals;
        LOCK(cs_main);

        // AcceptToMemoryPool() takes a transaction it may not change by a reference that is not const.
        CTransaction parent = spend.parent;
        CTransaction child = spend.child;

        CValidationState state_parent;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, parent, state_parent, nullptr),
                              "the payment to the two-part address was refused: " + state_parent.GetRejectReason());

        CValidationState state_child;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, child, state_child, nullptr),
                              "the spend by a signature section was refused: " + state_child.GetRejectReason());

        // A transaction that pays less for each byte follows the spend in the block.
        CTransaction later = plain;
        CValidationState state_later;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, later, state_later, nullptr),
                              "the transaction with no section was refused: " + state_later.GetRejectReason());
    }

    {
        const TipRestorer restore_tip;

        CBlock block;
        std::string err;
        BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);

        BOOST_CHECK_EQUAL(block.nVersion, 16);
        BOOST_CHECK_MESSAGE(Contains(block.vtx, spend.parent), "the block left out the payment");
        BOOST_CHECK_MESSAGE(Contains(block.vtx, spend.child), "the block left out the spend by a signature section");
        BOOST_CHECK(WITH_LOCK(cs_main, return hashBestChain) == block.GetHash(true));
        BOOST_CHECK(WITH_LOCK(cs_main, return nBestHeight) == gate);

        // Each transaction's place in the block's record is counted with the whole of those before it, a
        // section included: the spend and the transaction behind it are read back from their places.
        const auto place = [&block](const CTransaction& tx) {
            return std::find_if(block.vtx.begin(), block.vtx.end(),
                                [&tx](const CTransaction& other) { return other.GetHash() == tx.GetHash(); })
                   - block.vtx.begin();
        };

        BOOST_REQUIRE_LT(place(spend.child), place(plain));
        BOOST_REQUIRE_LT(place(plain), static_cast<std::ptrdiff_t>(block.vtx.size()));

        for (const CTransaction* tx : {&spend.child, &plain}) {
            CTransaction read;
            uint256 in_block;

            BOOST_REQUIRE(WITH_LOCK(cs_main, return GetTransaction(tx->GetHash(), read, in_block)));
            BOOST_CHECK(read.GetHash() == tx->GetHash());
            BOOST_CHECK(in_block == block.GetHash(true));
            BOOST_CHECK_EQUAL(read.sig_section.has_value(), tx->sig_section.has_value());
        }
    }

    BOOST_CHECK(WITH_LOCK(cs_main, return hashBestChain) == tip_before);

    mempool.clear();
}

//!
//! The pool asks the fee for every byte of a transaction, the bytes of its signature section included. A
//! spend that pays one unit less than the fee for its whole size is refused, though it pays several times
//! the fee for its base part alone, and one that pays the fee for its whole size is taken.
//!
BOOST_AUTO_TEST_CASE(from_v16_the_pool_asks_the_fee_for_a_sections_bytes)
{
    mempool.clear();

    const int gate = NextHeight();
    const grc_test::V15HeightGuard v15(0);
    const grc_test::ForcedArgGuard v16("blockv16height", ToString(gate));

    const OwnerKey owner(0x74);
    const SectionSpend probe = MakeSectionSpend(0, owner, 2 * COIN, gate);

    const unsigned int whole = TxSize(probe.child);
    const unsigned int base = whole - GetSigSectionSize(probe.child);
    const CAmount for_whole = GetMinFee(probe.child, 1000, GMF_RELAY, whole);
    const CAmount for_base = GetMinFee(probe.child, 1000, GMF_RELAY, base);

    BOOST_REQUIRE_GT(for_whole, 2 * for_base);

    // The same spend of the same coin, paying the fee given. The amount is written in the same bytes
    // whatever it is, so the size is the probe's.
    const auto paying = [&](const CAmount fee) {
        CMutableTransaction child;
        child.nTime = probe.parent.nTime;
        child.vin.resize(1);
        child.vin[0].prevout = COutPoint(probe.parent.GetHash(), 0);
        child.vout.resize(1);
        child.vout[0].nValue = probe.parent.vout[0].nValue - fee;
        child.vout[0].scriptPubKey = grc_test::PremineScript();

        SignSection(child, {probe.parent.vout[0]}, owner, {0}, gate);

        BOOST_REQUIRE_EQUAL(TxSize(CTransaction(child)), whole);

        return CTransaction(child);
    };

    const SignalsForThisCase signals;
    LOCK(cs_main);

    CTransaction parent = probe.parent;
    CValidationState state_parent;

    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, parent, state_parent, nullptr),
                          "the payment to the two-part address was refused: " + state_parent.GetRejectReason());

    {
        CTransaction short_by_one = paying(for_whole - 1);
        CValidationState state;

        BOOST_CHECK(!AcceptToMemoryPool(mempool, short_by_one, state, nullptr));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "insufficient-fee");
        BOOST_CHECK_EQUAL(state.GetDoS(), 0);
    }

    {
        CTransaction exact = paying(for_whole);
        CValidationState state;

        BOOST_CHECK_MESSAGE(AcceptToMemoryPool(mempool, exact, state, nullptr), state.GetRejectReason());
    }

    mempool.clear();
}

BOOST_AUTO_TEST_SUITE_END()

//!
//! FixSpentCoins and the inputs of an own unconfirmed transaction that the
//! wallet still tags in-mempool but the pool does not hold.
//!
//! A suite of its own, so it runs on a regtest chain of its own with its own
//! premine outputs; each case runs under WalletTxScope, as in the suite above.
//! The helpers it takes from inside that suite's namespace are reached through
//! the using-declarations below.
//!
BOOST_AUTO_TEST_SUITE(wallet_standing_spend_chain_tests, *boost::unit_test::fixture<grc_test::RegistryResetFor<GRC::ContractType::POOL_REGISTER>>() *boost::unit_test::fixture<grc_test::RegtestChainSetup>())

using miner_block_assembly_tests::CountNotices;
using miner_block_assembly_tests::CreateSignedSpend;
using miner_block_assembly_tests::DescribeRelayableCandidates;
using miner_block_assembly_tests::DropFromPoolSilently;
using miner_block_assembly_tests::InWallet;
using miner_block_assembly_tests::IsAbandonedInWallet;
using miner_block_assembly_tests::MaxSizeRestorer;
using miner_block_assembly_tests::OwnOutputSpent;
using miner_block_assembly_tests::SignalsForThisCase;

//!
//! A size eviction takes an own spend and its child out of the pool. The wallet
//! keeps both tagged in-mempool, the resend pass relays the parent and keeps
//! the child, and peers whose pools are not full may still hold both. Their
//! confirmed inputs must stay marked spent, or the wallet can build a
//! transaction that conflicts with them.
//!
//! The calls run in the startup order: ReleaseSpendsNotInActiveChain, then
//! FixSpentCoins. The check-only call is the count checkwallet reports.
//!
BOOST_FIXTURE_TEST_CASE(an_evicted_spend_and_its_kept_child_keep_their_inputs_through_fixspentcoins, grc_test::WalletTxScope)
{
    mempool.clear();

    const SignalsForThisCase signals;
    const MaxSizeRestorer max_size;

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 3u);

    CTransaction parent = CreateSpend(PremineCoinbase(), coins[0].n, 110000, 1);
    CTransaction child = CreateSignedSpend({{parent, 0}, {PremineCoinbase(), coins[1].n}}, 330000);
    BOOST_REQUIRE_GE(CAmount{110000}, GetMinFee(parent));
    BOOST_REQUIRE_GE(CAmount{330000}, GetMinFee(child));
    const uint256 parent_hash = parent.GetHash();
    const uint256 child_hash = child.GetHash();

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

    CValidationState state_parent, state_child;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, parent, state_parent, nullptr),
                          "parent rejected: " + state_parent.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, child, state_child, nullptr),
                          "child rejected: " + state_child.GetRejectReason());
    BOOST_REQUIRE(InWallet(parent_hash));
    BOOST_REQUIRE(InWallet(child_hash));
    BOOST_REQUIRE(OwnOutputSpent(coins[0].hash, coins[0].n));
    BOOST_REQUIRE(OwnOutputSpent(coins[1].hash, coins[1].n));

    mempool.SetMaxSize(mempool.DynamicMemoryUsage());

    CAmount fee_evictor = 0;
    CTransaction evictor = MakeCandidate(2, 1, 2100, fee_evictor);
    CValidationState state_evictor;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, evictor, state_evictor, nullptr),
                          "evicting spend rejected: " + state_evictor.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(!mempool.exists(parent_hash), "the size limit did not evict the parent");
    BOOST_REQUIRE_MESSAGE(!mempool.exists(child_hash), "the recursive removal did not take the child");

    // The parent is relayed; the child, whose input is now in neither the
    // index nor the pool, is kept for a later pass.
    BOOST_REQUIRE_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 1u);
    BOOST_REQUIRE(InWallet(child_hash));

    int released = 0;
    int64_t amount_released = 0;
    pwalletMain->ReleaseSpendsNotInActiveChain(released, amount_released);
    BOOST_CHECK(OwnOutputSpent(coins[0].hash, coins[0].n));
    BOOST_CHECK(OwnOutputSpent(coins[1].hash, coins[1].n));

    int check_mismatch = 0;
    int64_t check_amount = 0;
    pwalletMain->FixSpentCoins(check_mismatch, check_amount, /*fCheckOnly=*/true);
    BOOST_CHECK_EQUAL(check_mismatch, 0);
    BOOST_CHECK(OwnOutputSpent(coins[0].hash, coins[0].n));
    BOOST_CHECK(OwnOutputSpent(coins[1].hash, coins[1].n));

    int mismatch = 0;
    int64_t in_question = 0;
    pwalletMain->FixSpentCoins(mismatch, in_question);

    BOOST_CHECK_MESSAGE(OwnOutputSpent(coins[1].hash, coins[1].n),
                        "FixSpentCoins released the confirmed co-input of a child the resend pass kept");
    BOOST_CHECK_MESSAGE(OwnOutputSpent(coins[0].hash, coins[0].n),
                        "FixSpentCoins released the input of an evicted own spend the wallet still rebroadcasts");
    BOOST_CHECK_EQUAL(mismatch, 0);

    mempool.clear();
}

//!
//! The control for the case above: a child whose parent is inactive does not
//! keep its confirmed co-input. Inactive is the state a restart gives an own
//! send whose input the chain spent elsewhere. FixSpentCoins judges a parent
//! from the chain and the pool only, and this one is in neither the index nor
//! the pool, so the child no longer counts as able to confirm. (A parent a
//! disconnect stranded is inactive too and may be offered back; on that branch
//! the pass still errs toward freeing.)
//!
//! The first FixSpentCoins call settles whatever the wallet held before the
//! case, so the second call's count is this case's own.
//!
BOOST_FIXTURE_TEST_CASE(a_child_whose_parent_cannot_confirm_releases_its_coinput, grc_test::WalletTxScope)
{
    mempool.clear();

    const SignalsForThisCase signals;
    const MaxSizeRestorer max_size;

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 3u);

    CTransaction parent = CreateSpend(PremineCoinbase(), coins[0].n, 120000, 1);
    CTransaction child = CreateSignedSpend({{parent, 0}, {PremineCoinbase(), coins[1].n}}, 340000);
    BOOST_REQUIRE_GE(CAmount{120000}, GetMinFee(parent));
    BOOST_REQUIRE_GE(CAmount{340000}, GetMinFee(child));
    const uint256 parent_hash = parent.GetHash();
    const uint256 child_hash = child.GetHash();

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

    int mismatch = 0;
    int64_t in_question = 0;
    pwalletMain->FixSpentCoins(mismatch, in_question);

    CValidationState state_parent, state_child;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, parent, state_parent, nullptr),
                          "parent rejected: " + state_parent.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, child, state_child, nullptr),
                          "child rejected: " + state_child.GetRejectReason());
    BOOST_REQUIRE(InWallet(parent_hash));
    BOOST_REQUIRE(InWallet(child_hash));
    BOOST_REQUIRE(OwnOutputSpent(coins[0].hash, coins[0].n));
    BOOST_REQUIRE(OwnOutputSpent(coins[1].hash, coins[1].n));

    mempool.SetMaxSize(mempool.DynamicMemoryUsage());

    CAmount fee_evictor = 0;
    CTransaction evictor = MakeCandidate(2, 1, 2200, fee_evictor);
    CValidationState state_evictor;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, evictor, state_evictor, nullptr),
                          "evicting spend rejected: " + state_evictor.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(!mempool.exists(parent_hash), "the size limit did not evict the parent");
    BOOST_REQUIRE_MESSAGE(!mempool.exists(child_hash), "the recursive removal did not take the child");

    {
        LOCK(pwalletMain->cs_wallet);
        pwalletMain->mapWallet.at(parent_hash).SetTxState(TxStateInactive{false});
    }

    pwalletMain->FixSpentCoins(mismatch, in_question);

    BOOST_CHECK_MESSAGE(!OwnOutputSpent(coins[1].hash, coins[1].n),
                        "a child whose parent can never confirm still holds its confirmed co-input");
    BOOST_CHECK(!OwnOutputSpent(coins[0].hash, coins[0].n));
    BOOST_CHECK_EQUAL(mismatch, 2);

    mempool.clear();
}

//!
//! A spend whose input a mined block spent elsewhere can never confirm, and
//! neither can its child, so the child's confirmed co-input is freed.
//!
//! The wallet keeps the parent's in-mempool tag after the block; the case
//! requires that, since a re-tagged parent would test nothing here. The
//! signals are registered only while the two spends are pooled: the block
//! reaches the wallet through CreateAndProcessBlock's direct BlockConnected
//! call.
//!
BOOST_FIXTURE_TEST_CASE(a_spend_the_chain_conflicted_releases_its_childs_coinput, grc_test::WalletTxScope)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    CTransaction parent = CreateSpend(PremineCoinbase(), coins[0].n, 130000, 1);
    CTransaction child = CreateSignedSpend({{parent, 0}, {PremineCoinbase(), coins[1].n}}, 350000);
    BOOST_REQUIRE_GE(CAmount{130000}, GetMinFee(parent));
    BOOST_REQUIRE_GE(CAmount{350000}, GetMinFee(child));
    const uint256 parent_hash = parent.GetHash();
    const uint256 child_hash = child.GetHash();

    {
        const SignalsForThisCase signals;
        LOCK(cs_main);

        const std::string leaked = DescribeRelayableCandidates();
        BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

        CValidationState state_parent, state_child;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, parent, state_parent, nullptr),
                              "parent rejected: " + state_parent.GetRejectReason());
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, child, state_child, nullptr),
                              "child rejected: " + state_child.GetRejectReason());
        BOOST_REQUIRE(InWallet(parent_hash));
        BOOST_REQUIRE(InWallet(child_hash));
        BOOST_REQUIRE(OwnOutputSpent(coins[0].hash, coins[0].n));
        BOOST_REQUIRE(OwnOutputSpent(coins[1].hash, coins[1].n));

        DropFromPoolSilently();
    }

    CTransaction rival = CreateSpend(PremineCoinbase(), coins[0].n, 140000, 1);
    {
        LOCK(cs_main);
        CValidationState state_rival;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, rival, state_rival, nullptr),
                              "rival spend rejected: " + state_rival.GetRejectReason());
    }

    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);
    BOOST_REQUIRE_MESSAGE(Contains(block.vtx, rival), "the block left out the rival spend");
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE_MESSAGE(pwalletMain->mapWallet.at(parent_hash).isInMempool(),
                              "the wallet no longer tags the conflicted parent in-mempool");
    }

    int mismatch = 0;
    int64_t in_question = 0;
    pwalletMain->FixSpentCoins(mismatch, in_question);

    BOOST_CHECK_MESSAGE(!OwnOutputSpent(coins[1].hash, coins[1].n),
                        "a child of a chain-conflicted spend still holds its confirmed co-input");
    BOOST_CHECK(OwnOutputSpent(coins[0].hash, coins[0].n));

    mempool.clear();
}

//!
//! A spend whose input a different pooled transaction spends no longer counts
//! as able to confirm, judged from the pool, so its other confirmed input is
//! freed. The rival's coin stays marked: the pool holds its spender.
//!
BOOST_FIXTURE_TEST_CASE(a_spend_the_pool_conflicts_releases_its_other_input, grc_test::WalletTxScope)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    CTransaction spend = CreateSignedSpend({{PremineCoinbase(), coins[0].n}, {PremineCoinbase(), coins[1].n}}, 360000);
    BOOST_REQUIRE_GE(CAmount{360000}, GetMinFee(spend));
    const uint256 spend_hash = spend.GetHash();

    {
        const SignalsForThisCase signals;
        LOCK(cs_main);

        const std::string leaked = DescribeRelayableCandidates();
        BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

        CValidationState state_spend;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, spend, state_spend, nullptr),
                              "spend rejected: " + state_spend.GetRejectReason());
        BOOST_REQUIRE(InWallet(spend_hash));
        BOOST_REQUIRE(OwnOutputSpent(coins[0].hash, coins[0].n));
        BOOST_REQUIRE(OwnOutputSpent(coins[1].hash, coins[1].n));

        DropFromPoolSilently();
    }

    CTransaction rival = CreateSpend(PremineCoinbase(), coins[0].n, 370000, 1);

    LOCK(cs_main);

    CValidationState state_rival;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, rival, state_rival, nullptr),
                          "rival spend rejected: " + state_rival.GetRejectReason());
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE(pwalletMain->mapWallet.at(spend_hash).isInMempool());
    }
    BOOST_REQUIRE(!mempool.exists(spend_hash));

    int mismatch = 0;
    int64_t in_question = 0;
    pwalletMain->FixSpentCoins(mismatch, in_question);

    BOOST_CHECK_MESSAGE(!OwnOutputSpent(coins[1].hash, coins[1].n),
                        "the other input of a spend the pool conflicts is still marked spent");
    BOOST_CHECK(OwnOutputSpent(coins[0].hash, coins[0].n));

    mempool.clear();
}

//!
//! The case above, reached through a real block and a reorganize, so that the
//! FixSpentCoins call is the one ReorganizeChain makes after it disconnects a
//! block. The rival is mined, the block is disconnected, and the disconnect
//! returns the rival to the pool while the own spend stays tagged and unpooled.
//!
BOOST_FIXTURE_TEST_CASE(a_reorganize_frees_the_coinput_of_a_spend_the_pool_conflicts, grc_test::WalletTxScope)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    CTransaction spend = CreateSignedSpend({{PremineCoinbase(), coins[0].n}, {PremineCoinbase(), coins[1].n}}, 380000);
    BOOST_REQUIRE_GE(CAmount{380000}, GetMinFee(spend));
    const uint256 spend_hash = spend.GetHash();

    {
        const SignalsForThisCase signals;
        LOCK(cs_main);

        const std::string leaked = DescribeRelayableCandidates();
        BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

        CValidationState state_spend;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, spend, state_spend, nullptr),
                              "spend rejected: " + state_spend.GetRejectReason());
        BOOST_REQUIRE(InWallet(spend_hash));
        BOOST_REQUIRE(OwnOutputSpent(coins[0].hash, coins[0].n));
        BOOST_REQUIRE(OwnOutputSpent(coins[1].hash, coins[1].n));

        DropFromPoolSilently();
    }

    CTransaction rival = CreateSpend(PremineCoinbase(), coins[0].n, 390000, 1);
    const uint256 rival_hash = rival.GetHash();
    {
        LOCK(cs_main);
        CValidationState state_rival;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, rival, state_rival, nullptr),
                              "rival spend rejected: " + state_rival.GetRejectReason());
    }

    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);
    BOOST_REQUIRE_MESSAGE(Contains(block.vtx, rival), "the block left out the rival spend");
    BOOST_REQUIRE_MESSAGE(OwnOutputSpent(coins[1].hash, coins[1].n),
                          "the co-input was released before the reorganize");

    {
        LOCK(cs_main);
        BOOST_REQUIRE_MESSAGE(ForceReorganizeToHash(block.hashPrevBlock), "could not reorganize to the block's parent");
        BOOST_REQUIRE_MESSAGE(hashBestChain == block.hashPrevBlock, "the block's parent is not the tip after the reorganize");
    }

    BOOST_REQUIRE_MESSAGE(mempool.exists(rival_hash), "the reorganize did not return the rival spend to the pool");
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE(pwalletMain->mapWallet.at(spend_hash).isInMempool());
    }
    BOOST_REQUIRE(!mempool.exists(spend_hash));

    BOOST_CHECK_MESSAGE(!OwnOutputSpent(coins[1].hash, coins[1].n),
                        "a reorganize left the other input of a spend the pool conflicts marked spent");

    // WalletTxScope leaves confirmed entries alone, so a transaction of the
    // disconnected block that the wallet still holds as confirmed (the rival,
    // or the block's coinstake) would outlive this case.
    for (const CTransaction& tx : block.vtx) {
        const uint256 hash = tx.GetHash();
        bool still_confirmed = false;
        {
            LOCK(pwalletMain->cs_wallet);
            const auto it = pwalletMain->mapWallet.find(hash);
            still_confirmed = it != pwalletMain->mapWallet.end() && it->second.isConfirmed();
        }
        BOOST_TEST_MESSAGE("disconnected block's wallet entry after the reorganize: " << hash.ToString() << " "
                           << (still_confirmed ? "confirmed, erased here" : "not confirmed"));
        if (still_confirmed) pwalletMain->EraseFromWallet(hash);
    }

    mempool.clear();
}

//!
//! A size eviction takes a low-rate child out of the pool and leaves its
//! higher-rate parent pooled. The wallet keeps the child tagged in-mempool,
//! and its parent is in the pool, so its confirmed co-input stays marked.
//!
BOOST_FIXTURE_TEST_CASE(an_evicted_child_of_a_pooled_parent_keeps_its_coinput, grc_test::WalletTxScope)
{
    mempool.clear();

    const SignalsForThisCase signals;
    const MaxSizeRestorer max_size;

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 3u);

    CTransaction parent = CreateSpend(PremineCoinbase(), coins[0].n, 600000, 1);
    CTransaction child = CreateSignedSpend({{parent, 0}, {PremineCoinbase(), coins[1].n}}, 160000);
    BOOST_REQUIRE_GE(CAmount{600000}, GetMinFee(parent));
    BOOST_REQUIRE_GE(CAmount{160000}, GetMinFee(child));
    const uint256 parent_hash = parent.GetHash();
    const uint256 child_hash = child.GetHash();

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

    CValidationState state_parent, state_child;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, parent, state_parent, nullptr),
                          "parent rejected: " + state_parent.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, child, state_child, nullptr),
                          "child rejected: " + state_child.GetRejectReason());
    BOOST_REQUIRE(InWallet(parent_hash));
    BOOST_REQUIRE(InWallet(child_hash));
    BOOST_REQUIRE(OwnOutputSpent(coins[0].hash, coins[0].n));
    BOOST_REQUIRE(OwnOutputSpent(coins[1].hash, coins[1].n));

    mempool.SetMaxSize(mempool.DynamicMemoryUsage());

    CAmount fee_evictor = 0;
    CTransaction evictor = MakeCandidate(2, 1, 2400, fee_evictor);
    CValidationState state_evictor;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, evictor, state_evictor, nullptr),
                          "evicting spend rejected: " + state_evictor.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(mempool.exists(parent_hash), "the size limit evicted the parent too");
    BOOST_REQUIRE_MESSAGE(!mempool.exists(child_hash), "the size limit did not evict the child");
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE(pwalletMain->mapWallet.at(child_hash).isInMempool());
    }

    int mismatch = 0;
    int64_t in_question = 0;
    pwalletMain->FixSpentCoins(mismatch, in_question);

    BOOST_CHECK_MESSAGE(OwnOutputSpent(coins[1].hash, coins[1].n),
                        "FixSpentCoins released the confirmed co-input of an evicted child whose parent is pooled");
    BOOST_CHECK(OwnOutputSpent(coins[0].hash, coins[0].n));

    mempool.clear();
}

//!
//! A spend whose input a different pooled transaction spends can never
//! confirm, so neither can its child nor the child's own child, and the
//! grandchild's confirmed co-input is freed. The grandchild's fee is chosen
//! so that its hash compares below the child's as a uint256 (byte by byte
//! over the stored hash, not the order of the hex txids): FixSpentCoins
//! walks the transactions it still counts as able to confirm in that order,
//! so it reaches the grandchild while the child still counts, and drops the
//! grandchild only in a later pass, once the child is gone.
//!
//! Which premine outputs the case spends depends on the blocks the earlier
//! cases mined, so both fees are searched here rather than fixed, and the
//! case stops at a REQUIRE if no pair of fees in the ranges gives that order.
//!
BOOST_FIXTURE_TEST_CASE(a_grandchild_of_a_spend_the_pool_conflicts_releases_its_coinput, grc_test::WalletTxScope)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    CTransaction parent = CreateSpend(PremineCoinbase(), coins[0].n, 170000, 1);
    BOOST_REQUIRE_GE(CAmount{170000}, GetMinFee(parent));
    const uint256 parent_hash = parent.GetHash();

    std::optional<CTransaction> child;
    CAmount fee_child = 0;
    for (CAmount fee = 180000; fee < 180000 + 64 * 1000; fee += 1000) {
        CTransaction candidate = CreateSpend(parent, 0, fee, 1);
        if (candidate.GetHash().data()[0] >= 0x80) {
            child = candidate;
            fee_child = fee;
            break;
        }
    }
    BOOST_REQUIRE_MESSAGE(child.has_value(), "no child fee in the range gives a hash in the upper half of the uint256 order");
    BOOST_REQUIRE_GE(fee_child, GetMinFee(*child));
    const uint256 child_hash = child->GetHash();

    std::optional<CTransaction> grandchild;
    CAmount fee_grandchild = 0;
    for (CAmount fee = 450000; fee < 450000 + 64 * 1000; fee += 1000) {
        CTransaction candidate = CreateSignedSpend({{*child, 0}, {PremineCoinbase(), coins[1].n}}, fee);
        if (candidate.GetHash() < child_hash) {
            grandchild = candidate;
            fee_grandchild = fee;
            break;
        }
    }
    BOOST_REQUIRE_MESSAGE(grandchild.has_value(), "no grandchild fee in the range gives a hash below the child's as a uint256");
    const uint256 grandchild_hash = grandchild->GetHash();
    BOOST_REQUIRE_MESSAGE(grandchild_hash < child_hash, "the grandchild's hash does not compare below the child's as a uint256");
    BOOST_REQUIRE_GE(fee_grandchild, GetMinFee(*grandchild));
    BOOST_TEST_MESSAGE("child fee " << fee_child << ", grandchild fee " << fee_grandchild << " give a grandchild hash below the child's");

    {
        const SignalsForThisCase signals;
        LOCK(cs_main);

        const std::string leaked = DescribeRelayableCandidates();
        BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

        CValidationState state_parent, state_child, state_grandchild;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, parent, state_parent, nullptr),
                              "parent rejected: " + state_parent.GetRejectReason());
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, *child, state_child, nullptr),
                              "child rejected: " + state_child.GetRejectReason());
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, *grandchild, state_grandchild, nullptr),
                              "grandchild rejected: " + state_grandchild.GetRejectReason());
        BOOST_REQUIRE(InWallet(parent_hash));
        BOOST_REQUIRE(InWallet(child_hash));
        BOOST_REQUIRE(InWallet(grandchild_hash));
        BOOST_REQUIRE(OwnOutputSpent(coins[0].hash, coins[0].n));
        BOOST_REQUIRE(OwnOutputSpent(coins[1].hash, coins[1].n));

        DropFromPoolSilently();
    }

    CTransaction rival = CreateSpend(PremineCoinbase(), coins[0].n, 190000, 1);

    LOCK(cs_main);

    CValidationState state_rival;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, rival, state_rival, nullptr),
                          "rival spend rejected: " + state_rival.GetRejectReason());
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE(pwalletMain->mapWallet.at(parent_hash).isInMempool());
        BOOST_REQUIRE(pwalletMain->mapWallet.at(child_hash).isInMempool());
        BOOST_REQUIRE(pwalletMain->mapWallet.at(grandchild_hash).isInMempool());
    }
    BOOST_REQUIRE(!mempool.exists(parent_hash));
    BOOST_REQUIRE(!mempool.exists(child_hash));
    BOOST_REQUIRE(!mempool.exists(grandchild_hash));

    int mismatch = 0;
    int64_t in_question = 0;
    pwalletMain->FixSpentCoins(mismatch, in_question);

    BOOST_CHECK_MESSAGE(!OwnOutputSpent(coins[1].hash, coins[1].n),
                        "a grandchild of a spend the pool conflicts still holds its confirmed co-input");
    BOOST_CHECK(OwnOutputSpent(coins[0].hash, coins[0].n));

    mempool.clear();
}

//!
//! Abandoning a spend leaves an input marked while the pool holds another
//! spend of it, and releases the input nothing else spends. The wallet never
//! recorded the pooled spend: it reached the pool while the wallet was not
//! listening, as a spend from a copy of this wallet can, or one of a key
//! imported since (the rescan reads blocks, not the pool).
//!
BOOST_FIXTURE_TEST_CASE(abandoning_a_spend_keeps_an_input_the_pool_spends_marked, grc_test::WalletTxScope)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    CTransaction spend = CreateSignedSpend({{PremineCoinbase(), coins[0].n}, {PremineCoinbase(), coins[1].n}}, 420000);
    BOOST_REQUIRE_GE(CAmount{420000}, GetMinFee(spend));
    const uint256 spend_hash = spend.GetHash();

    CTransaction rival = CreateSpend(PremineCoinbase(), coins[0].n, 430000, 1);
    const uint256 rival_hash = rival.GetHash();

    {
        const SignalsForThisCase signals;
        LOCK(cs_main);

        const std::string leaked = DescribeRelayableCandidates();
        BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

        CValidationState state_spend;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, spend, state_spend, nullptr),
                              "spend rejected: " + state_spend.GetRejectReason());
        BOOST_REQUIRE(InWallet(spend_hash));
        BOOST_REQUIRE(OwnOutputSpent(coins[0].hash, coins[0].n));
        BOOST_REQUIRE(OwnOutputSpent(coins[1].hash, coins[1].n));

        DropFromPoolSilently();
    }

    LOCK(cs_main);

    CValidationState state_rival;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, rival, state_rival, nullptr),
                          "rival spend rejected: " + state_rival.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(!InWallet(rival_hash), "the wallet recorded a rival it was not listening for");

    BOOST_REQUIRE(pwalletMain->AbandonTransaction(spend_hash));
    BOOST_REQUIRE(IsAbandonedInWallet(spend_hash));

    BOOST_CHECK_MESSAGE(OwnOutputSpent(coins[0].hash, coins[0].n),
                        "abandoning a spend released an input the pool spends");
    BOOST_CHECK_MESSAGE(!OwnOutputSpent(coins[1].hash, coins[1].n),
                        "abandoning a spend did not release an input nothing else spends");

    mempool.clear();
}

//!
//! The same for an input a block spends. The block's spend is erased from the
//! wallet after the block, so nothing the wallet holds spends the input: the
//! state of a wallet copy that has not seen the other copy's confirmed spend.
//! FixSpentCoins marks such an input spent from the index; abandoning must not
//! clear it first.
//!
BOOST_FIXTURE_TEST_CASE(abandoning_a_spend_keeps_an_input_a_block_spends_marked, grc_test::WalletTxScope)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    CTransaction spend = CreateSignedSpend({{PremineCoinbase(), coins[0].n}, {PremineCoinbase(), coins[1].n}}, 440000);
    BOOST_REQUIRE_GE(CAmount{440000}, GetMinFee(spend));
    const uint256 spend_hash = spend.GetHash();

    CTransaction rival = CreateSpend(PremineCoinbase(), coins[0].n, 450000, 1);
    const uint256 rival_hash = rival.GetHash();

    {
        const SignalsForThisCase signals;
        LOCK(cs_main);

        const std::string leaked = DescribeRelayableCandidates();
        BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

        CValidationState state_spend;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, spend, state_spend, nullptr),
                              "spend rejected: " + state_spend.GetRejectReason());
        BOOST_REQUIRE(InWallet(spend_hash));
        BOOST_REQUIRE(OwnOutputSpent(coins[0].hash, coins[0].n));
        BOOST_REQUIRE(OwnOutputSpent(coins[1].hash, coins[1].n));

        DropFromPoolSilently();
    }

    {
        LOCK(cs_main);
        CValidationState state_rival;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, rival, state_rival, nullptr),
                              "rival spend rejected: " + state_rival.GetRejectReason());
    }

    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(CreateAndProcessBlock(block, err), "could not mine: " << err);
    BOOST_REQUIRE_MESSAGE(Contains(block.vtx, rival), "the block left out the rival spend");

    LOCK(cs_main);

    pwalletMain->EraseFromWallet(rival_hash);
    BOOST_REQUIRE(!InWallet(rival_hash));
    BOOST_REQUIRE(OwnOutputSpent(coins[0].hash, coins[0].n));

    BOOST_REQUIRE(pwalletMain->AbandonTransaction(spend_hash));
    BOOST_REQUIRE(IsAbandonedInWallet(spend_hash));

    BOOST_CHECK_MESSAGE(OwnOutputSpent(coins[0].hash, coins[0].n),
                        "abandoning a spend released an input a block spends");
    BOOST_CHECK_MESSAGE(!OwnOutputSpent(coins[1].hash, coins[1].n),
                        "abandoning a spend did not release an input nothing else spends");

    mempool.clear();
}

//!
//! Abandoning a spend announces each parent whose output it released. A
//! listener that re-reads a transaction's outputs on CT_UPDATED, as the GUI coin
//! store does, would otherwise keep the released coin out of its list:
//! committing the spend announced the parent when it marked the output, and the
//! release is the matching announcement.
//!
BOOST_FIXTURE_TEST_CASE(abandoning_a_spend_announces_the_parent_whose_output_it_released, grc_test::WalletTxScope)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 1u);

    CTransaction spend = CreateSpend(PremineCoinbase(), coins[0].n, 460000, 1);
    BOOST_REQUIRE_GE(CAmount{460000}, GetMinFee(spend));
    const uint256 spend_hash = spend.GetHash();

    {
        const SignalsForThisCase signals;
        LOCK(cs_main);

        const std::string leaked = DescribeRelayableCandidates();
        BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

        CValidationState state_spend;
        BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, spend, state_spend, nullptr),
                              "spend rejected: " + state_spend.GetRejectReason());
        BOOST_REQUIRE(InWallet(spend_hash));
        BOOST_REQUIRE(OwnOutputSpent(coins[0].hash, coins[0].n));

        DropFromPoolSilently();
    }

    std::vector<std::pair<uint256, ChangeType>> seen;
    boost::signals2::scoped_connection watch = pwalletMain->NotifyTransactionChanged.connect(
        [&seen](CWallet*, const uint256& hash, ChangeType status) { seen.emplace_back(hash, status); });

    LOCK(cs_main);

    const size_t seen_before = seen.size();
    BOOST_REQUIRE(pwalletMain->AbandonTransaction(spend_hash));
    BOOST_REQUIRE(!OwnOutputSpent(coins[0].hash, coins[0].n));

    BOOST_CHECK_EQUAL(CountNotices(seen, seen_before, PremineCoinbase().GetHash(), CT_UPDATED), 1);

    mempool.clear();
}

//!
//! A send the pool refuses at commit is abandoned there. CommitTransaction
//! records the send and marks its inputs spent before the pool sees it. The
//! refusal here is txn-mempool-conflict: the pool holds a spend of one input
//! that the wallet never recorded, as in
//! abandoning_a_spend_keeps_an_input_the_pool_spends_marked. That is the
//! conflict a real send can meet: every caller holds cs_main from coin
//! selection through the commit, so a spend the wallet had recorded would have
//! kept the coin out of selection. The user is told the send failed, so its
//! other input goes back to coin selection while the rival's stays marked,
//! and the resend pass never offers the send to peers, not even once nothing
//! in the pool conflicts with it.
//!
BOOST_FIXTURE_TEST_CASE(a_send_the_pool_refuses_at_commit_is_abandoned_and_releases_its_other_input, grc_test::WalletTxScope)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    CTransaction send = CreateSignedSpend({{PremineCoinbase(), coins[0].n}, {PremineCoinbase(), coins[1].n}}, 400000);
    BOOST_REQUIRE_GE(CAmount{400000}, GetMinFee(send));
    const uint256 send_hash = send.GetHash();

    CTransaction rival = CreateSpend(PremineCoinbase(), coins[0].n, 410000, 1);
    const uint256 rival_hash = rival.GetHash();

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

    CValidationState state_alone;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, send, state_alone, nullptr, 0, /*test_only=*/true),
                          "the pool would refuse the send without the rival: " + state_alone.GetRejectReason());

    CValidationState state_rival;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, rival, state_rival, nullptr),
                          "rival spend rejected: " + state_rival.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(!InWallet(rival_hash), "the wallet recorded a rival it was not listening for");

    CValidationState state_conflict;
    BOOST_REQUIRE(!AcceptToMemoryPool(mempool, send, state_conflict, nullptr, 0, /*test_only=*/true));
    BOOST_REQUIRE_EQUAL(state_conflict.GetRejectReason(), "txn-mempool-conflict");

    CWalletTx wtx(pwalletMain, send);
    CReserveKey reservekey(pwalletMain);
    BOOST_REQUIRE_MESSAGE(!pwalletMain->CommitTransaction(wtx, reservekey),
                          "the pool accepted a send that conflicts with a pooled spend");
    BOOST_REQUIRE(!mempool.exists(send_hash));
    BOOST_REQUIRE_MESSAGE(InWallet(send_hash), "CommitTransaction did not record the send");

    BOOST_CHECK_MESSAGE(IsAbandonedInWallet(send_hash), "a send the pool refused at commit is not abandoned");
    BOOST_CHECK_MESSAGE(!OwnOutputSpent(coins[1].hash, coins[1].n),
                        "a send the pool refused at commit still holds an input nothing else spends");
    BOOST_CHECK_MESSAGE(OwnOutputSpent(coins[0].hash, coins[0].n),
                        "abandoning the refused send released the input the pooled rival spends");

    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);

    int check_mismatch = 0;
    int64_t check_amount = 0;
    pwalletMain->FixSpentCoins(check_mismatch, check_amount, /*fCheckOnly=*/true);
    BOOST_CHECK_EQUAL(check_mismatch, 0);

    // With the rival gone the pool would take the send, so a resend pass that
    // offered an abandoned transaction back would count it here.
    mempool.clear();
    BOOST_CHECK_EQUAL(pwalletMain->ResendWalletTransactions(/*fForce=*/true), 0u);
}

//!
//! A send committed again after its abandonment is released again. A retry
//! that rebuilds the same inputs, outputs and time, as a scripted
//! consolidateunspent retry within the same second can, commits the identical
//! transaction. AddToWallet merges it into the abandoned entry, which keeps its
//! state, and CommitTransaction marks the inputs spent once more. The pool
//! refuses it for the same reason, and the abandon that follows has to release
//! them again rather than stop at "already abandoned".
//!
BOOST_FIXTURE_TEST_CASE(a_send_committed_again_after_its_abandonment_is_released_again, grc_test::WalletTxScope)
{
    mempool.clear();

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2u);

    CTransaction send = CreateSignedSpend({{PremineCoinbase(), coins[0].n}, {PremineCoinbase(), coins[1].n}}, 470000);
    BOOST_REQUIRE_GE(CAmount{470000}, GetMinFee(send));
    const uint256 send_hash = send.GetHash();

    CTransaction rival = CreateSpend(PremineCoinbase(), coins[0].n, 480000, 1);
    const uint256 rival_hash = rival.GetHash();

    LOCK(cs_main);

    const std::string leaked = DescribeRelayableCandidates();
    BOOST_REQUIRE_MESSAGE(leaked.empty(), "relayable candidates left by a sibling case: " << leaked);

    CValidationState state_rival;
    BOOST_REQUIRE_MESSAGE(AcceptToMemoryPool(mempool, rival, state_rival, nullptr),
                          "rival spend rejected: " + state_rival.GetRejectReason());
    BOOST_REQUIRE_MESSAGE(!InWallet(rival_hash), "the wallet recorded a rival it was not listening for");

    {
        CWalletTx wtx(pwalletMain, send);
        CReserveKey reservekey(pwalletMain);
        BOOST_REQUIRE(!pwalletMain->CommitTransaction(wtx, reservekey));
    }
    BOOST_REQUIRE(IsAbandonedInWallet(send_hash));
    BOOST_REQUIRE(!OwnOutputSpent(coins[1].hash, coins[1].n));

    {
        CWalletTx wtx(pwalletMain, send);
        CReserveKey reservekey(pwalletMain);
        BOOST_REQUIRE(!pwalletMain->CommitTransaction(wtx, reservekey));
    }
    BOOST_CHECK(IsAbandonedInWallet(send_hash));
    BOOST_CHECK_MESSAGE(!OwnOutputSpent(coins[1].hash, coins[1].n),
                        "a send committed again after its abandonment still holds an input nothing else spends");
    BOOST_CHECK(OwnOutputSpent(coins[0].hash, coins[0].n));

    mempool.clear();
}

BOOST_AUTO_TEST_SUITE_END()
