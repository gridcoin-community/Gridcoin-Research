// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

// Tests for ComputeBlockVersion(height): the pure block-header-version ladder
// the staking miner uses to stamp new blocks. This is a follow-up to #2955 /
// #3121, where the miner was never taught to produce v15 blocks at the V15
// gate while AcceptBlock had been taught to require them, so the staker emitted
// v14 blocks its own validator rejected ("reject too old nVersion = 14") and
// the chain self-halted at BlockV15Height. That bug survived the unit tests and
// a 3-agent adversarial review precisely because the version selection was
// buried inline in the stake-assembly path with no unit coverage. These tests
// pin the ladder to the chainparams gate heights and tie the miner default to
// the AcceptBlock version band so the same hole cannot silently re-open.

#include <boost/test/unit_test.hpp>

#include <chainparams.h>
#include <consensus/params.h>
#include <miner.h>
#include <primitives/block.h>
#include <test/state_guard.h>
#include <tinyformat.h>

#include <limits>
#include <string>

namespace {
//! Mirror of the V12..V16 rungs of the two-sided block-version band enforced in
//! AcceptBlock (src/validation.cpp): a block at \p height is accepted only when
//! its version is neither "too old" (below the highest active gate) nor "too
//! new" (at or above a not-yet-active gate). The real band also carries the
//! legacy ProtocolV2 / V8..V11 rungs; they are omitted here because every
//! height these tests exercise sits at or above the V12 gate (the lowest is
//! v13 - 1, still far above the mainnet V12 activation), where all omitted
//! lower gates are already active and thus constant — so the retained rungs
//! classify those heights identically to the full band. Kept parallel to
//! the validator so the assertions below fail loudly if the miner default ever
//! drifts outside the band the network will actually accept; if the tested
//! height set is ever lowered below the V12 gate, restore the missing rungs.
bool AcceptedByVersionBand(int height, int32_t nVersion)
{
    const bool too_old =
        (IsV12Enabled(height) && nVersion < 12)
        || (IsV13Enabled(height) && nVersion < 13)
        || (IsV14Enabled(height) && nVersion < 14)
        || (IsV15Enabled(height) && nVersion < 15)
        || (IsV16Enabled(height) && nVersion < 16);

    const bool too_new =
        (!IsV12Enabled(height) && nVersion >= 12)
        || (!IsV13Enabled(height) && nVersion >= 13)
        || (!IsV14Enabled(height) && nVersion >= 14)
        || (!IsV15Enabled(height) && nVersion >= 15)
        || (!IsV16Enabled(height) && nVersion >= 16);

    return !too_old && !too_new;
}
} // namespace

BOOST_AUTO_TEST_SUITE(block_version_tests)

// The ladder must map each half-open height band to its version rung, checked
// against the live chainparams gate heights (read, not hard-coded, so the test
// tracks any future re-pinning of the gates).
BOOST_AUTO_TEST_CASE(compute_block_version_ladder_matches_gate_heights)
{
    SelectParams(CBaseChainParams::MAIN);
    const Consensus::Params& consensus = Params().GetConsensus();

    const int v13 = consensus.BlockV13Height;
    const int v14 = consensus.BlockV14Height;
    const int v15 = GetBlockV15Height();

    // Local copy so the Boost comparison macros, which bind their operands by
    // const reference, do not ODR-use the CBlock::CURRENT_VERSION static (it
    // has an in-class initializer but no out-of-line definition).
    const int current_version = CBlock::CURRENT_VERSION;

    // The bands below are only meaningful if the gates are ordered and V13/V14
    // are finite; mainnet satisfies this (V15 may be inert at INT_MAX). The
    // v16 gate is not below the v15 gate.
    BOOST_REQUIRE_LT(0, v13);
    BOOST_REQUIRE_LT(v13, v14);
    BOOST_REQUIRE_LT(v14, v15);
    BOOST_REQUIRE_LE(v15, GetBlockV16Height());

    // Below V13 -> 12.
    BOOST_CHECK_EQUAL(ComputeBlockVersion(v13 - 1), 12);

    // [V13, V14) -> 13, at both ends of the half-open band.
    BOOST_CHECK_EQUAL(ComputeBlockVersion(v13), 13);
    BOOST_CHECK_EQUAL(ComputeBlockVersion(v14 - 1), 13);

    // [V14, V15) -> 14, at both ends of the half-open band.
    BOOST_CHECK_EQUAL(ComputeBlockVersion(v14), 14);
    BOOST_CHECK_EQUAL(ComputeBlockVersion(v15 - 1), 14);

    // At the v15 gate -> 15 where the v16 gate is higher, and CURRENT_VERSION
    // where the two are one height. With both inert at INT_MAX on mainnet that
    // height is the topmost representable one, which no block reaches; the
    // case below pins both gates to heights a chain can have.
    BOOST_CHECK_EQUAL(ComputeBlockVersion(v15), v15 < GetBlockV16Height() ? 15 : current_version);
}

// With both gates at heights a chain can have, the two top bands: version 15
// from the v15 gate to the block below the v16 gate, and CURRENT_VERSION from
// the v16 gate. The miner's version is inside the AcceptBlock band at each end
// of both.
BOOST_AUTO_TEST_CASE(compute_block_version_v15_and_v16_bands)
{
    SelectParams(CBaseChainParams::MAIN);

    const int v14 = Params().GetConsensus().BlockV14Height;
    const int v15 = v14 + 1000;
    const int v16 = v15 + 1000;

    const grc_test::V15HeightGuard v15_guard(v15);
    const grc_test::ForcedArgGuard v16_guard("blockv16height", strprintf("%d", v16));

    BOOST_REQUIRE_EQUAL(GetBlockV15Height(), v15);
    BOOST_REQUIRE_EQUAL(GetBlockV16Height(), v16);

    // Local copy: see the case above.
    const int current_version = CBlock::CURRENT_VERSION;

    BOOST_CHECK_EQUAL(ComputeBlockVersion(v15 - 1), 14);
    BOOST_CHECK_EQUAL(ComputeBlockVersion(v15), 15);
    BOOST_CHECK_EQUAL(ComputeBlockVersion(v16 - 1), 15);
    BOOST_CHECK_EQUAL(ComputeBlockVersion(v16), current_version);
    BOOST_CHECK_EQUAL(ComputeBlockVersion(v16 + 1), current_version);
    BOOST_CHECK_EQUAL(current_version, 16);

    for (int height : {v15 - 1, v15, v16 - 1, v16, v16 + 1}) {
        BOOST_CHECK_MESSAGE(
            AcceptedByVersionBand(height, ComputeBlockVersion(height)),
            "miner version " << ComputeBlockVersion(height)
                             << " rejected by AcceptBlock band at height " << height);
    }

    // The band refuses the neighbouring versions at each side of the v16 gate.
    BOOST_CHECK(!AcceptedByVersionBand(v16 - 1, 16));
    BOOST_CHECK(!AcceptedByVersionBand(v16, 15));
}

// No network has a height for block version 16. The release that schedules it
// sets the height, and this case changes with it.
BOOST_AUTO_TEST_CASE(v16_is_not_scheduled_on_any_network)
{
    for (const std::string& network : {CBaseChainParams::MAIN, CBaseChainParams::TESTNET, CBaseChainParams::REGTEST}) {
        const auto params = CreateChainParams(network);

        BOOST_CHECK_MESSAGE(params->GetConsensus().BlockV16Height == std::numeric_limits<int>::max(), network);
        BOOST_CHECK_MESSAGE(params->GetConsensus().BlockV15Height <= params->GetConsensus().BlockV16Height, network);
    }
}

// The version the miner stamps must fall inside the AcceptBlock band at every
// gate boundary. This is the exact property that failed in #2955: the miner
// produced 14 at a height where the validator required >= 15. Cross-checking
// ComputeBlockVersion against the mirrored band at each boundary turns that
// end-to-end-only failure into a unit tripwire.
BOOST_AUTO_TEST_CASE(miner_version_inside_accept_band_at_gate_boundaries)
{
    SelectParams(CBaseChainParams::MAIN);
    const Consensus::Params& consensus = Params().GetConsensus();

    const int v13 = consensus.BlockV13Height;
    const int v14 = consensus.BlockV14Height;
    const int v15 = GetBlockV15Height();

    for (int height : {v13 - 1, v13, v14 - 1, v14, v15 - 1, v15}) {
        BOOST_CHECK_MESSAGE(
            AcceptedByVersionBand(height, ComputeBlockVersion(height)),
            "miner version " << ComputeBlockVersion(height)
                             << " rejected by AcceptBlock band at height " << height);
    }
}

// Regression guard for the CURRENT_VERSION knob itself: the miner default at a
// V15 height must be at least the AcceptBlock v15 lower bound, and at a V16
// height at least the v16 lower bound. If a future edit lowered
// CBlock::CURRENT_VERSION below 16 the staker would once again emit a version
// its own validator rejects, self-halting the chain at the gate.
BOOST_AUTO_TEST_CASE(current_version_tracks_the_top_gates_lower_bound)
{
    SelectParams(CBaseChainParams::MAIN);

    // Local copy: the Boost macro binds by const reference (ODR-use) and the
    // CBlock::CURRENT_VERSION static has no out-of-line definition.
    const int current_version = CBlock::CURRENT_VERSION;

    BOOST_CHECK_GE(current_version, 16);
    BOOST_CHECK_GE(ComputeBlockVersion(GetBlockV15Height()), 15);
    BOOST_CHECK_GE(ComputeBlockVersion(GetBlockV16Height()), 16);
}

// The release that schedules block version 15 on a network sets BlockV15Height and the five heights set with it to
// one height. Testnet's are scheduled.
BOOST_AUTO_TEST_CASE(testnet_v15_heights_are_one_height)
{
    const auto testnet = CreateChainParams(CBaseChainParams::TESTNET);
    const Consensus::Params& consensus = testnet->GetConsensus();
    const int v15 = consensus.BlockV15Height;

    BOOST_CHECK_LT(consensus.BlockV14Height, v15);
    BOOST_CHECK_LT(v15, std::numeric_limits<int>::max());
    BOOST_CHECK_EQUAL(consensus.PollMultiAddressHeight, v15);
    BOOST_CHECK_EQUAL(consensus.MessageContractDisableHeight, v15);
    BOOST_CHECK_EQUAL(consensus.AutoGreylistDeepCopyHeight, v15);
    BOOST_CHECK_EQUAL(consensus.AutoGreylistTotalCreditFixHeight, v15);
    BOOST_CHECK_EQUAL(consensus.AutoGreylistRedesignHeight, v15);
}

BOOST_AUTO_TEST_SUITE_END()
