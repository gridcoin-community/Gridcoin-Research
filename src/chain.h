// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2021 The Bitcoin Core developers
// Copyright (c) 2014-2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_CHAIN_H
#define BITCOIN_CHAIN_H

#include "arith_uint256.h"
#include "primitives/block.h"
#include "sync.h"
#include "uint256.h"

#include <atomic>
#include <unordered_map>

class CBlockIndex;

// BlockHasher lives in primitives/block.h (extracted in #3060); use it here for
// the block-hash-keyed mapBlockIndex rather than redefining it.
typedef std::unordered_map<uint256, CBlockIndex*, BlockHasher> BlockMap;

//! The chain-state lock. Guards the active-chain globals below.
extern CCriticalSection cs_main;

//! Active chain state, extracted from main.h (issue #3030, workstream A6) and
//! defined in chain.cpp (issue #3125 C9). Note: a stale extern for a
//! nBestChainTrust global was removed in the C9 move -- it had no definition
//! anywhere; the chain-tip trust lives in g_chain_trust
//! (gridcoin/staking/chain_trust.h).
extern BlockMap mapBlockIndex GUARDED_BY(cs_main);
extern CBlockIndex* pindexGenesisBlock GUARDED_BY(cs_main);
extern int nBestHeight GUARDED_BY(cs_main);
//! A copy of nBestHeight for code that may not take cs_main to read it. The
//! node stores it on the line after every assignment to nBestHeight and nowhere
//! else, so a reader sees the height of a recent tip and nothing that is
//! consistent with the rest of the chain state. During a reorganization that
//! is each height on the way down and up again. A unit test that sets
//! nBestHeight by hand leaves the copy as it is.
extern std::atomic<int> g_tip_height;
extern uint256 hashBestChain GUARDED_BY(cs_main);
extern CBlockIndex* pindexBest GUARDED_BY(cs_main);
extern std::atomic<bool> g_reorg_in_progress;
// Sync clocks updated by UpdateSyncTime() (node/chainman.cpp) and read by
// OutOfSyncByAge() (main.cpp).
extern std::atomic<int64_t> g_previous_block_time;
extern std::atomic<int64_t> g_nTimeBestReceived;
// The scraper sync state, kept by EvaluateScraperSync() (validation.cpp). The
// first is the side the state was last on, true for out of sync. The second is
// whether block version 15 applies to the block after the best block, set by
// UpdateSyncTime().
extern std::atomic<bool> g_scraper_sync_latched;
extern std::atomic<bool> g_scraper_sync_in_force;

#endif // BITCOIN_CHAIN_H
