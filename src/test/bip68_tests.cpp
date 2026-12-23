// Copyright (c) 2024-2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <boost/test/unit_test.hpp>

#include "consensus/tx_verify.h"
#include "primitives/block.h"
#include "primitives/transaction.h"

#include <algorithm>
#include <cstdint>
#include <vector>

BOOST_AUTO_TEST_SUITE(bip68_tests)

BOOST_AUTO_TEST_CASE(sequence_lock_constants)
{
    // Verify BIP68 constant values match specification
    BOOST_CHECK_EQUAL(SEQUENCE_FINAL, 0xffffffff);
    BOOST_CHECK_EQUAL(SEQUENCE_LOCKTIME_DISABLE_FLAG, (1U << 31));
    BOOST_CHECK_EQUAL(SEQUENCE_LOCKTIME_TYPE_FLAG, (1U << 22));
    // sign-compare checked: SEQUENCE_LOCKTIME_MASK is uint32_t; 0x0000ffffU is a non-negative literal, so both sides are unsigned.
    BOOST_CHECK_EQUAL(SEQUENCE_LOCKTIME_MASK, 0x0000ffffU);
    BOOST_CHECK_EQUAL(SEQUENCE_LOCKTIME_GRANULARITY, 9);
}

BOOST_AUTO_TEST_CASE(sequence_disabled_flag)
{
    // A transaction with version < 2 should have sequence locks trivially satisfied
    CMutableTransaction tx;
    tx.nVersion = 1;
    tx.vin.resize(1);
    tx.vin[0].nSequence = 10; // 10 blocks relative locktime

    std::vector<int> prevHeights = {100};
    CBlockIndex block;
    CBlockIndex prevBlock;
    prevBlock.nHeight = 109;
    block.pprev = &prevBlock;
    block.nHeight = 110;

    auto result = CalculateSequenceLocks(CTransaction(tx), 0, prevHeights, block);
    // v1 tx should always satisfy
    BOOST_CHECK_EQUAL(result.first, 0);
    BOOST_CHECK_EQUAL(result.second, -1);
}

BOOST_AUTO_TEST_CASE(sequence_lock_disabled_flag_on_input)
{
    CMutableTransaction tx;
    tx.nVersion = 2;
    tx.vin.resize(1);
    // Set the disable flag - this input should not be constrained
    tx.vin[0].nSequence = SEQUENCE_LOCKTIME_DISABLE_FLAG | 10;

    std::vector<int> prevHeights = {100};
    CBlockIndex block;
    CBlockIndex prevBlock;
    prevBlock.nHeight = 99;
    block.pprev = &prevBlock;
    block.nHeight = 100;

    auto result = CalculateSequenceLocks(CTransaction(tx), 0, prevHeights, block);
    // With disable flag, locks should be trivially satisfied
    BOOST_CHECK_EQUAL(result.first, -1);
    BOOST_CHECK_EQUAL(result.second, -1);
}

BOOST_AUTO_TEST_CASE(sequence_lock_height_based)
{
    CMutableTransaction tx;
    tx.nVersion = 2;
    tx.vin.resize(1);
    tx.vin[0].nSequence = 10; // 10 blocks relative locktime

    std::vector<int> prevHeights = {100};
    CBlockIndex block;
    CBlockIndex prevBlock;
    prevBlock.nHeight = 109;
    block.pprev = &prevBlock;
    block.nHeight = 110;

    auto result = CalculateSequenceLocks(CTransaction(tx), 0, prevHeights, block);
    // Min height = nCoinHeight + nSequence - 1 = 100 + 10 - 1 = 109
    BOOST_CHECK_EQUAL(result.first, 109);
    BOOST_CHECK_EQUAL(result.second, -1);

    // At height 110, the lock should be satisfied (109 < 110)
    BOOST_CHECK(EvaluateSequenceLocks(block, result));
}

BOOST_AUTO_TEST_CASE(sequence_lock_height_based_not_satisfied)
{
    CMutableTransaction tx;
    tx.nVersion = 2;
    tx.vin.resize(1);
    tx.vin[0].nSequence = 10; // 10 blocks relative locktime

    std::vector<int> prevHeights = {100};
    CBlockIndex block;
    CBlockIndex prevBlock;
    prevBlock.nHeight = 108;
    block.pprev = &prevBlock;
    block.nHeight = 109;

    auto result = CalculateSequenceLocks(CTransaction(tx), 0, prevHeights, block);
    // Min height = 100 + 10 - 1 = 109
    BOOST_CHECK_EQUAL(result.first, 109);

    // At height 109, the lock should NOT be satisfied (109 >= 109)
    BOOST_CHECK(!EvaluateSequenceLocks(block, result));
}

BOOST_AUTO_TEST_CASE(sequence_lock_multiple_inputs)
{
    CMutableTransaction tx;
    tx.nVersion = 2;
    tx.vin.resize(3);
    tx.vin[0].nSequence = 5;   // 5 blocks from height 100
    tx.vin[1].nSequence = 10;  // 10 blocks from height 90
    tx.vin[2].nSequence = SEQUENCE_LOCKTIME_DISABLE_FLAG; // disabled

    std::vector<int> prevHeights = {100, 90, 50};
    CBlockIndex block;
    CBlockIndex prevBlock;
    prevBlock.nHeight = 109;
    block.pprev = &prevBlock;
    block.nHeight = 110;

    auto result = CalculateSequenceLocks(CTransaction(tx), 0, prevHeights, block);
    // input 0: 100 + 5 - 1 = 104
    // input 1: 90 + 10 - 1 = 99
    // input 2: disabled
    // max = 104
    BOOST_CHECK_EQUAL(result.first, 104);
    BOOST_CHECK_EQUAL(result.second, -1);

    BOOST_CHECK(EvaluateSequenceLocks(block, result));
}

// A time lock counts from the median time past of the block before the one that holds the coin, on the branch of the
// block that is judged.
BOOST_AUTO_TEST_CASE(sequence_lock_time_based_counts_from_the_branch_of_the_block)
{
    const auto extend = [](std::vector<CBlockIndex>& blocks, CBlockIndex* const parent, const unsigned int spacing) {
        for (size_t i = 0; i < blocks.size(); ++i) {
            CBlockIndex& block = blocks[i];

            block.pprev = i ? &blocks[i - 1] : parent;
            block.nHeight = block.pprev ? block.pprev->nHeight + 1 : 0;
            block.nTime = block.pprev ? block.pprev->nTime + spacing : 1700000000;
        }
    };

    // The branches differ in their block spacing, so a block of one has another time than the block of the other at
    // the same height.
    std::vector<CBlockIndex> main_branch(300);
    std::vector<CBlockIndex> side_branch(100);
    extend(main_branch, nullptr, 90);
    extend(side_branch, &main_branch[199], 150);

    const uint32_t units = 3;

    CMutableTransaction tx;
    tx.nVersion = 2;
    tx.vin.resize(1);
    tx.vin[0].nSequence = SEQUENCE_LOCKTIME_TYPE_FLAG | units;

    for (CBlockIndex* const tip : {&main_branch.back(), &side_branch.back()}) {
        CBlockIndex block;
        block.pprev = tip;
        block.nHeight = tip->nHeight + 1;

        // The last one is the height given to a coin that is not in a block yet.
        for (const int coin_height : {0, 1, 2, 199, 200, 201, 202, 250, tip->nHeight, tip->nHeight + 1}) {
            const CBlockIndex* before_coin = tip;

            while (before_coin->nHeight > std::max(coin_height - 1, 0)) {
                before_coin = before_coin->pprev;
            }

            std::vector<int> heights = {coin_height};
            const auto locks = CalculateSequenceLocks(CTransaction(tx), 0, heights, block);

            BOOST_CHECK_EQUAL(locks.first, -1);
            BOOST_CHECK_EQUAL(locks.second,
                              before_coin->GetMedianTimePast() + (int64_t{units} << SEQUENCE_LOCKTIME_GRANULARITY) - 1);
        }

        // A coin above the block that is judged has no block before it on the branch, and counts from time 0.
        std::vector<int> heights = {tip->nHeight + 2};
        const auto locks = CalculateSequenceLocks(CTransaction(tx), 0, heights, block);

        BOOST_CHECK_EQUAL(locks.second, (int64_t{units} << SEQUENCE_LOCKTIME_GRANULARITY) - 1);
    }
}

BOOST_AUTO_TEST_SUITE_END()
