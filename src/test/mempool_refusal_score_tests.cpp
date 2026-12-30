// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

//! The misbehaviour score of the memory pool's refusals that depend on the
//! height a rule starts at. Such a refusal depends on the node's own state, and
//! carries no score. Also the order in which a transaction's inputs and its
//! sequence locks are judged.

#include "amount.h"
#include "chainparams.h"
#include "consensus/tx_verify.h"
#include "consensus/validation.h"
#include "gridcoin/beacon.h"
#include "gridcoin/claim.h"
#include "gridcoin/contract/contract.h"
#include "gridcoin/cpid.h"
#include "gridcoin/sidestake.h"
#include "key.h"
#include "primitives/transaction.h"
#include "random.h"
#include "script/script.h"
#include "script/sign.h"
#include "sync.h"
#include "test/chain_setup.h"
#include "test/state_guard.h"
#include "test/test_gridcoin.h"
#include "tinyformat.h"
#include "txdb.h"
#include "txmempool.h"
#include "uint256.h"
#include "validation.h"

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <string>
#include <vector>

using grc_test::CreateSpendWithContract;
using grc_test::PremineCoinbase;
using grc_test::SpendablePremineOutputs;

namespace {
//! What the memory pool made of a transaction offered to it, as one from a peer is.
struct Offered
{
    bool m_accepted = false;
    int m_score = -1;       //!< The misbehaviour score of the refusal, or -1 if the transaction was not found invalid.
    std::string m_reason;

    explicit Offered(const CTransaction& tx)
    {
        LOCK(cs_main);

        CTransaction offered = tx;
        CValidationState state;
        m_accepted = AcceptToMemoryPool(mempool, offered, state, nullptr);

        int score = 0;

        if (state.IsInvalid(score)) {
            m_score = score;
        }

        m_reason = state.GetRejectReason();
    }
};

//! A funded transaction that carries \p contract.
CTransaction TransactionWith(const GRC::Contract& contract)
{
    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE(!coins.empty());

    return CreateSpendWithContract(PremineCoinbase(), coins[0].n, COIN, contract);
}

//! A spend of the premine output \p coin with the sequence number \p sequence. Without \p sign it carries two
//! pushes in place of the signature and the key.
CTransaction SpendWithSequence(const COutPoint& coin, const uint32_t sequence, const bool sign)
{
    CMutableTransaction mtx;
    mtx.nVersion = 2;
    mtx.nTime = grc_test::FixtureTxTime();
    mtx.vin.emplace_back(coin, CScript() << OP_1 << OP_1, sequence);
    mtx.vout.emplace_back(PremineCoinbase().vout[coin.n].nValue - COIN, grc_test::PremineScript());

    if (sign) {
        BOOST_REQUIRE(SignSignature(grc_test::PremineKeystore(), PremineCoinbase(), mtx, 0));
    }

    return CTransaction(mtx);
}

//! A version 3 spend of the premine output \p coin. With \p with_section it is written with a signature
//! section, an empty one: the form of a transaction asks whether it holds one, not what the section holds.
CTransaction VersionThreeSpend(const COutPoint& coin, const bool with_section)
{
    CMutableTransaction mtx;
    mtx.nVersion = 3;
    mtx.nTime = grc_test::FixtureTxTime();
    mtx.vin.emplace_back(coin);
    mtx.vout.emplace_back(PremineCoinbase().vout[coin.n].nValue - COIN, grc_test::PremineScript());

    if (with_section) {
        mtx.sig_section.emplace();
    }

    return CTransaction(mtx);
}

//! Records a premine output as spent in the transaction index during its lifetime.
class SpentInIndex
{
public:
    explicit SpentInIndex(const COutPoint& coin) : m_hash(coin.hash)
    {
        LOCK(cs_main);

        CTxDB txdb;
        BOOST_REQUIRE(txdb.ReadTxIndex(m_hash, m_before));

        CTxIndex spent = m_before;
        spent.vSpent.at(coin.n) = CDiskTxPos(1, 1, 1);
        BOOST_REQUIRE(txdb.UpdateTxIndex(m_hash, spent));
    }

    ~SpentInIndex()
    {
        LOCK(cs_main);

        CTxDB().UpdateTxIndex(m_hash, m_before);
    }

    SpentInIndex(const SpentInIndex&) = delete;
    SpentInIndex& operator=(const SpentInIndex&) = delete;

private:
    uint256 m_hash;
    CTxIndex m_before;
};
} // anonymous namespace

BOOST_AUTO_TEST_SUITE(mempool_refusal_score_tests, *boost::unit_test::fixture<grc_test::RegtestChainSetup>())

BOOST_AUTO_TEST_CASE(a_claim_outside_a_coinbase_is_refused_without_a_score_from_v15)
{
    const grc_test::V15HeightGuard v15(0);

    const Offered offered(TransactionWith(GRC::MakeContract<GRC::Claim>(GRC::ContractAction::ADD, GRC::Claim())));

    BOOST_CHECK(!offered.m_accepted);
    BOOST_CHECK_EQUAL(offered.m_reason, "claim-outside-coinbase");
    BOOST_CHECK_EQUAL(offered.m_score, 0);
}

BOOST_AUTO_TEST_CASE(a_beacon_removal_without_the_current_key_is_refused_without_a_score_from_v15)
{
    const grc_test::V15HeightGuard v15(0);

    CKey key;
    key.MakeNewKey(false);

    // A removal for a CPID that has no current beacon. The payload is of version 4, as a block of block version 15
    // carries.
    GRC::BeaconPayload payload {4, GRC::Cpid(InsecureRandBytes(16)), GRC::Beacon(key.GetPubKey())};
    BOOST_REQUIRE(payload.Sign(key, GRC::ContractAction::REMOVE, uint256()));

    const Offered offered(TransactionWith(GRC::MakeContract<GRC::BeaconPayload>(GRC::ContractAction::REMOVE, payload)));

    BOOST_CHECK(!offered.m_accepted);
    BOOST_CHECK_EQUAL(offered.m_reason, "bad-beacon-remove");
    BOOST_CHECK_EQUAL(offered.m_score, 0);
}

// An advertisement of a key that is pending for another CPID is refused from v15. The refusal depends on what the
// node's registry holds, so it carries no score.
BOOST_AUTO_TEST_CASE(an_advertisement_of_a_key_held_by_another_cpid_is_refused_without_a_score_from_v15)
{
    const grc_test::V15HeightGuard v15(0);

    CKey key;
    key.MakeNewKey(false);

    const GRC::Cpid holder(InsecureRandBytes(16));
    const GRC::Cpid other(InsecureRandBytes(16));

    // Neither CPID has a record in the registry, so each advertisement is signed over none.
    const auto advertisement = [&key](const GRC::Cpid& cpid) {
        GRC::BeaconPayload payload {4, cpid, GRC::Beacon(key.GetPubKey())};
        BOOST_REQUIRE(payload.Sign(key, GRC::ContractAction::ADD, uint256()));
        return GRC::MakeContract<GRC::BeaconPayload>(GRC::ContractAction::ADD, payload);
    };

    {
        LOCK(cs_main);

        GRC::GetBeaconRegistry().Reset();

        const GRC::Contract contract = advertisement(holder);

        CMutableTransaction pending_tx;
        pending_tx.nTime = pindexBest->nTime;
        pending_tx.vContracts.push_back(contract);

        GRC::GetBeaconRegistry().Add({contract, CTransaction(pending_tx), nullptr});
    }

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE(!coins.empty());

    const GRC::Contract contract = advertisement(other);
    const Offered offered(CreateSpendWithContract(
        PremineCoinbase(), coins[0].n, COIN, contract, 0, contract.RequiredBurnAmount()));

    {
        LOCK(cs_main);
        GRC::GetBeaconRegistry().Reset();
    }

    BOOST_CHECK(!offered.m_accepted);
    BOOST_CHECK_EQUAL(offered.m_reason, "bad-beacon-key");
    BOOST_CHECK_EQUAL(offered.m_score, 0);
}

// A beacon payload is of the version that the block it would be mined in carries: version 4 from block version 15,
// a lower version below it. The refusal depends on the node's height and carries no score.
BOOST_AUTO_TEST_CASE(a_beacon_payload_of_the_other_side_s_version_is_refused_without_a_score)
{
    CKey key;
    key.MakeNewKey(false);

    const auto advertisement = [&key](const uint32_t payload_version) {
        GRC::BeaconPayload payload {payload_version, GRC::Cpid(InsecureRandBytes(16)), GRC::Beacon(key.GetPubKey())};
        BOOST_REQUIRE(payload.Sign(key, GRC::ContractAction::ADD, uint256()));
        return GRC::MakeContract<GRC::BeaconPayload>(GRC::ContractAction::ADD, payload);
    };

    {
        // Below block version 15, which the fixture chain is by default, a version 4 payload is refused.
        const Offered offered(TransactionWith(advertisement(4)));

        BOOST_CHECK(!offered.m_accepted);
        BOOST_CHECK_EQUAL(offered.m_reason, "bad-beacon-version");
        BOOST_CHECK_EQUAL(offered.m_score, 0);
    }

    {
        const grc_test::V15HeightGuard v15(0);

        const Offered offered(TransactionWith(advertisement(2)));

        BOOST_CHECK(!offered.m_accepted);
        BOOST_CHECK_EQUAL(offered.m_reason, "bad-beacon-version");
        BOOST_CHECK_EQUAL(offered.m_score, 0);
    }
}

// A mandatory sidestake that names an address of a post-quantum form is refused below block version 16. The
// refusal depends on the node's height and carries no score. From the gate the address is no reason to refuse
// the contract.
BOOST_AUTO_TEST_CASE(a_sidestake_to_a_post_quantum_address_is_refused_without_a_score_below_v16)
{
    const grc_test::V15HeightGuard v15(0);

    const CTransaction with_sidestake = TransactionWith(GRC::MakeContract<GRC::SideStakePayload>(
        uint32_t {3},
        GRC::ContractAction::ADD,
        uint32_t {1},
        CTxDestination(TwoPartAddressHash(uint256(std::vector<unsigned char>(32, 0x51)))),
        GRC::Allocation(1, 10),
        std::string {},
        GRC::MandatorySideStake::MandatorySideStakeStatus::MANDATORY));

    const int next_height = WITH_LOCK(cs_main, return nBestHeight + 1);

    BOOST_REQUIRE(!IsV16Enabled(next_height));

    {
        const Offered offered(with_sidestake);

        BOOST_CHECK(!offered.m_accepted);
        BOOST_CHECK_EQUAL(offered.m_reason, "bad-sidestake-destination");
        BOOST_CHECK_EQUAL(offered.m_score, 0);
    }

    const grc_test::ForcedArgGuard v16("blockv16height", strprintf("%d", next_height));

    BOOST_REQUIRE(IsV16Enabled(next_height));

    // This one is refused further on: it does not spend the master key's coin.
    {
        const Offered offered(with_sidestake);

        BOOST_CHECK(!offered.m_accepted);
        BOOST_CHECK_NE(offered.m_reason, "bad-sidestake-destination");
    }
}

// A signature section below block version 16 is refused with no score: the refusal depends on the node's height.
// From the gate the refusals of a transaction's form keep their score.
BOOST_AUTO_TEST_CASE(a_signature_section_below_v16_is_refused_without_a_score)
{
    const grc_test::V15HeightGuard v15(0);

    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE(!coins.empty());

    const CTransaction with_section = VersionThreeSpend(coins[0], true);
    const CTransaction without_section = VersionThreeSpend(coins[0], false);

    const int next_height = WITH_LOCK(cs_main, return nBestHeight + 1);

    BOOST_REQUIRE(!IsV16Enabled(next_height));

    {
        const Offered offered(with_section);

        BOOST_CHECK(!offered.m_accepted);
        BOOST_CHECK_EQUAL(offered.m_reason, "bad-txns-sigsection-early");
        BOOST_CHECK_EQUAL(offered.m_score, 0);
    }

    const grc_test::ForcedArgGuard v16("blockv16height", strprintf("%d", next_height));

    BOOST_REQUIRE(IsV16Enabled(next_height));

    {
        const Offered offered(without_section);

        BOOST_CHECK(!offered.m_accepted);
        BOOST_CHECK_EQUAL(offered.m_reason, "bad-txns-sigsection-missing");
        BOOST_CHECK_EQUAL(offered.m_score, 100);
    }

    // The transaction refused above for its section now passes the form check, and is refused further on.
    {
        const Offered offered(with_section);

        BOOST_CHECK(!offered.m_accepted);
        BOOST_CHECK_NE(offered.m_reason, "bad-txns-sigsection-early");
    }
}

// The inputs are judged before the sequence locks: a spent output, then the signatures, then the locks.
BOOST_AUTO_TEST_CASE(the_inputs_are_judged_before_the_sequence_locks)
{
    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE(!coins.empty());

    const COutPoint& coin = coins[0];
    const uint32_t unsatisfied = 1000;

    {
        // A spent output.
        const SpentInIndex spent(coin);
        const uint64_t before = g_connectinputs_signature_checks.load();
        const Offered offered(SpendWithSequence(coin, unsatisfied, true));

        BOOST_CHECK(!offered.m_accepted);
        BOOST_CHECK_EQUAL(offered.m_reason, "");
        BOOST_CHECK_EQUAL(offered.m_score, -1);
        BOOST_CHECK_EQUAL(g_connectinputs_signature_checks.load() - before, 0U);
    }

    {
        // A signature that is not valid.
        const uint64_t before = g_connectinputs_signature_checks.load();
        const Offered offered(SpendWithSequence(coin, unsatisfied, false));

        BOOST_CHECK(!offered.m_accepted);
        BOOST_CHECK_EQUAL(offered.m_score, 100);
        BOOST_CHECK_EQUAL(g_connectinputs_signature_checks.load() - before, 1U);
    }

    {
        // Only the lock.
        const uint64_t before = g_connectinputs_signature_checks.load();
        const Offered offered(SpendWithSequence(coin, unsatisfied, true));

        BOOST_CHECK(!offered.m_accepted);
        BOOST_CHECK_EQUAL(offered.m_reason, "non-BIP68-final");
        BOOST_CHECK_EQUAL(offered.m_score, 0);
        BOOST_CHECK_EQUAL(g_connectinputs_signature_checks.load() - before, 1U);
    }

    {
        // The same spend without a relative lock is accepted.
        LOCK(cs_main);

        CTransaction tx = SpendWithSequence(coin, SEQUENCE_FINAL, true);
        CValidationState state;

        BOOST_CHECK(AcceptToMemoryPool(mempool, tx, state, nullptr, 0, /*test_only=*/true));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "");
    }
}

// An input without a relative lock has no part in whether the sequence locks of a transaction are satisfied.
BOOST_AUTO_TEST_CASE(an_input_without_a_relative_lock_does_not_count_for_the_sequence_locks)
{
    const std::vector<COutPoint> coins = SpendablePremineOutputs();
    BOOST_REQUIRE_GE(coins.size(), 2U);

    LOCK(cs_main);

    const auto satisfied = [](const std::vector<CTxIn>& inputs) EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
        CMutableTransaction mtx;
        mtx.nVersion = 2;
        mtx.vin = inputs;

        return CheckSequenceLocks(CTransaction(mtx), 0, pindexBest);
    };

    const COutPoint unknown_coin(uint256S("0x01"), 0);

    // Locks of one block and of none. A coin of the genesis block counts as one of the next block, so one block is not
    // satisfied.
    const CTxIn one_block(coins[0], CScript(), 1);
    const CTxIn no_wait(coins[0], CScript(), 0);

    BOOST_CHECK(!satisfied({one_block}));
    BOOST_CHECK(satisfied({no_wait}));

    for (const COutPoint& other : {coins[1], unknown_coin}) {
        for (const uint32_t sequence : {SEQUENCE_FINAL, SEQUENCE_LOCKTIME_DISABLE_FLAG | 1000}) {
            const CTxIn no_lock(other, CScript(), sequence);

            BOOST_CHECK(satisfied({no_lock}));
            BOOST_CHECK(satisfied({no_lock, no_wait}));
            BOOST_CHECK(satisfied({no_wait, no_lock}));
            BOOST_CHECK(!satisfied({no_lock, one_block}));
            BOOST_CHECK(!satisfied({one_block, no_lock}));
        }
    }
}

BOOST_AUTO_TEST_SUITE_END()
