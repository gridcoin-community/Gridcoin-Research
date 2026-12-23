// Copyright (c) 2014-present The Bitcoin Core developers
// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "arith_uint256.h"
#include "chain.h"
#include "chainparams.h"
#include "primitives/block.h"
#include "random.h"
#include "sync.h"
#include "test/chain_setup.h"
#include "test/state_guard.h"
#include "test/test_gridcoin.h"
#include "txdb.h"
#include "uint256.h"

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace {
//! A run of block index entries. Each entry's hash is its height plus a tag for the branch. The entries are not in
//! mapBlockIndex.
struct Branch
{
    std::vector<uint256> m_hashes;
    std::vector<CBlockIndex> m_blocks;

    //! \p length entries on top of \p parent, or from height 0 when \p parent is null.
    Branch(const size_t length, CBlockIndex* const parent, const uint32_t tag, const bool build_skip = true)
        : m_hashes(length), m_blocks(length)
    {
        const int first = parent ? parent->nHeight + 1 : 0;

        for (size_t i = 0; i < length; ++i) {
            CBlockIndex& block = m_blocks[i];

            m_hashes[i] = ArithToUint256((arith_uint256(tag) << 128) + arith_uint256(first + i));

            block.phashBlock = &m_hashes[i];
            block.nHeight = first + static_cast<int>(i);
            block.pprev = i ? &m_blocks[i - 1] : parent;

            if (build_skip) {
                block.BuildSkip();
            }
        }
    }
};

//! The ancestor of \p pindex at \p height, found by following the parents one at a time.
const CBlockIndex* AncestorByParents(const CBlockIndex* pindex, const int height)
{
    if (height < 0 || height > pindex->nHeight) {
        return nullptr;
    }

    while (pindex && pindex->nHeight > height) {
        pindex = pindex->pprev;
    }

    return pindex && pindex->nHeight == height ? pindex : nullptr;
}

//! The hashes of a locator for \p pindex, taken by following the parents one at a time: the last eleven blocks, then
//! steps that double, then the network's genesis block.
std::vector<uint256> LocatorByParents(const CBlockIndex* pindex)
{
    std::vector<uint256> have;
    int step = 1;

    while (pindex) {
        have.push_back(pindex->GetBlockHash());

        for (int i = 0; pindex && i < step; ++i) {
            pindex = pindex->pprev;
        }

        if (have.size() > 10) {
            step *= 2;
        }
    }

    have.push_back(Params().IsMockableChain() ? hashGenesisBlockRegTest
                   : OnTestnet()              ? hashGenesisBlockTestNet
                                              : hashGenesisBlock);

    return have;
}
} // anonymous namespace

BOOST_AUTO_TEST_SUITE(skiplist_tests)

BOOST_AUTO_TEST_CASE(a_skip_pointer_leads_to_an_ancestor_further_back)
{
    Branch main(300000, nullptr, 0);

    BOOST_CHECK(main.m_blocks[0].pskip == nullptr);

    for (size_t i = 1; i < main.m_blocks.size(); ++i) {
        const CBlockIndex* const skip = main.m_blocks[i].pskip;

        BOOST_REQUIRE(skip);
        BOOST_REQUIRE_LT(skip->nHeight, main.m_blocks[i].nHeight);
        BOOST_REQUIRE(skip == &main.m_blocks[skip->nHeight]);
    }

    for (int i = 0; i < 1000; ++i) {
        const int from = InsecureRandRange(main.m_blocks.size() - 1);
        const int to = InsecureRandRange(from + 1);

        BOOST_CHECK(main.m_blocks.back().GetAncestor(from) == &main.m_blocks[from]);
        BOOST_CHECK(main.m_blocks[from].GetAncestor(to) == &main.m_blocks[to]);
        BOOST_CHECK(main.m_blocks[from].GetAncestor(0) == main.m_blocks.data());
    }
}

// The lookup gives the block found by following the parents, with and without skip pointers, on the main branch and on
// one that splits off it.
BOOST_AUTO_TEST_CASE(an_ancestor_is_the_block_found_by_following_the_parents)
{
    for (const bool build_skip : {true, false}) {
        Branch main(3000, nullptr, 0, build_skip);
        Branch side(1000, &main.m_blocks[1999], 1, build_skip);

        for (const CBlockIndex* const from : {&main.m_blocks[0], &main.m_blocks[1], &main.m_blocks[2],
                                              &main.m_blocks[1999], &main.m_blocks[2000], &main.m_blocks[2048],
                                              &main.m_blocks.back(), &side.m_blocks[0], &side.m_blocks[1],
                                              &side.m_blocks[47], &side.m_blocks.back()}) {
            for (int height = -2; height <= from->nHeight + 2; ++height) {
                BOOST_REQUIRE_MESSAGE(from->GetAncestor(height) == AncestorByParents(from, height),
                                      "from height " << from->nHeight << ", hash " << from->GetBlockHash().ToString()
                                                     << ", to height " << height << ", skip pointers " << build_skip);
            }
        }
    }
}

// A branch can end above height 0, or lack a block at a height. The lookup gives null for a height with no block.
BOOST_AUTO_TEST_CASE(a_height_with_no_block_on_the_branch_has_no_ancestor)
{
    std::vector<CBlockIndex> blocks(200);

    for (size_t i = 0; i < blocks.size(); ++i) {
        // Heights 100 to 199, then 250 to 349.
        blocks[i].nHeight = static_cast<int>(i) + (i < 100 ? 100 : 150);
        blocks[i].pprev = i ? &blocks[i - 1] : nullptr;
        blocks[i].BuildSkip();
    }

    for (const CBlockIndex& from : blocks) {
        for (int height = 0; height <= 360; ++height) {
            BOOST_REQUIRE_MESSAGE(from.GetAncestor(height) == AncestorByParents(&from, height),
                                  "from height " << from.nHeight << " to height " << height);
        }
    }
}

// A locator names the same blocks, in the same order, as one built by following the parents one at a time.
BOOST_AUTO_TEST_CASE(a_locator_names_the_blocks_found_by_following_the_parents)
{
    Branch main(20000, nullptr, 0);
    Branch side(5000, &main.m_blocks[14999], 1);
    Branch without_skip(3000, nullptr, 2, false);

    std::vector<const CBlockIndex*> starts;

    // Each length around the point where the steps begin to double, and longer ones on both branches.
    for (size_t i = 0; i < 80; ++i) {
        starts.push_back(&main.m_blocks[i]);
    }

    for (size_t i = 80; i < main.m_blocks.size(); i += 97) {
        starts.push_back(&main.m_blocks[i]);
    }

    for (size_t i = 0; i < side.m_blocks.size(); i += 53) {
        starts.push_back(&side.m_blocks[i]);
    }

    starts.push_back(&main.m_blocks.back());
    starts.push_back(&side.m_blocks.back());
    starts.push_back(&without_skip.m_blocks.back());

    for (const CBlockIndex* const start : starts) {
        const CBlockLocator locator(start);

        BOOST_CHECK_MESSAGE(locator.vHave == LocatorByParents(start),
                            "locator from height " << start->nHeight << ", hash " << start->GetBlockHash().ToString());
    }

    const CBlockIndex* const none = nullptr;
    BOOST_CHECK(CBlockLocator(none).vHave == LocatorByParents(none));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(skiplist_chain_tests, *boost::unit_test::fixture<grc_test::RegtestChainSetup>())

// A block that is added to the index gets its skip pointer, and so does each entry of an index read from disk.
BOOST_AUTO_TEST_CASE(the_block_index_has_its_skip_pointers_when_blocks_are_added_and_when_it_is_loaded)
{
    for (int i = 0; i < 6; ++i) {
        CBlock block;
        std::string err;
        BOOST_REQUIRE_MESSAGE(grc_test::CreateAndProcessBlock(block, err), err);
    }

    LOCK(cs_main);

    const auto check_tip = [](const CBlockIndex* const tip) {
        BOOST_REQUIRE(tip);
        BOOST_REQUIRE_GE(tip->nHeight, 6);

        int entries = 0;

        for (const CBlockIndex* pindex = tip; pindex->pprev; pindex = pindex->pprev) {
            BOOST_REQUIRE(pindex->pskip);
            BOOST_CHECK_LT(pindex->pskip->nHeight, pindex->nHeight);
            BOOST_CHECK(pindex->pskip == AncestorByParents(pindex, pindex->pskip->nHeight));
            ++entries;
        }

        for (int height = 0; height <= tip->nHeight; ++height) {
            BOOST_CHECK(tip->GetAncestor(height) == AncestorByParents(tip, height));
        }

        return entries;
    };

    const int entries = check_tip(pindexBest);
    const uint256 tip_hash = hashBestChain;

    // Puts the index and the tip aside, and back at the end of the case.
    grc_test::StateGuard guard(grc_test::StateGuard::CHAIN);

    CTxDB txdb("r");
    BOOST_REQUIRE(txdb.LoadBlockIndex());
    BOOST_REQUIRE(hashBestChain == tip_hash);

    BOOST_CHECK_EQUAL(check_tip(pindexBest), entries);
}

BOOST_AUTO_TEST_SUITE_END()
