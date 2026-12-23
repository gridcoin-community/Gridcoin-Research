// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "primitives/block.h"
#include "chain.h"


// These methods are defined out-of-line (rather than inline in primitives/block.h)
// because they reference chain-state globals declared in chain.h — pindexBest,
// mapBlockIndex, pindexGenesisBlock — and the genesis-block hashes.
// Keeping them here lets primitives/block.h stay free of chain.h. The
// EXCLUSIVE_LOCKS_REQUIRED(cs_main) annotations live on the in-class declarations
// in the header and are intentionally not repeated on these definitions.

// -fastindex flag (moved from main.cpp, issue #3125 C9; declared in block.h).
bool fUseFastIndex = false;

bool CBlockIndex::IsInMainChain() const
{
    return (pnext || this == pindexBest);
}

namespace {
//! Turns the lowest set bit of a number off.
int InvertLowestOne(int n)
{
    return n & (n - 1);
}

//! The height that the skip pointer of a block at \p height leads to.
int GetSkipHeight(int height)
{
    if (height < 2) {
        return 0;
    }

    // Any height below this one would do. This choice keeps the number of steps between two blocks logarithmic in
    // their distance.
    return (height & 1) ? InvertLowestOne(InvertLowestOne(height - 1)) + 1 : InvertLowestOne(height);
}
} // anonymous namespace

const CBlockIndex* CBlockIndex::GetAncestor(int height) const
{
    if (height < 0 || height > nHeight) {
        return nullptr;
    }

    const CBlockIndex* walk = this;

    while (walk && walk->nHeight > height) {
        const CBlockIndex* const skip = walk->pskip;

        // Follow the skip pointer unless it leads past the height, or the parent's skip pointer is the better one.
        if (skip
            && (skip->nHeight == height
                || (skip->nHeight > height
                    && !(GetSkipHeight(walk->nHeight - 1) < skip->nHeight - 2
                         && GetSkipHeight(walk->nHeight - 1) >= height)))) {
            walk = skip;
        } else {
            walk = walk->pprev;
        }
    }

    return walk && walk->nHeight == height ? walk : nullptr;
}

CBlockIndex* CBlockIndex::GetAncestor(int height)
{
    return const_cast<CBlockIndex*>(static_cast<const CBlockIndex*>(this)->GetAncestor(height));
}

void CBlockIndex::BuildSkip()
{
    if (pprev) {
        pskip = pprev->GetAncestor(GetSkipHeight(nHeight));
    }
}

uint256 CDiskBlockIndex::GetBlockHash() const
{
    if (fUseFastIndex && (nTime < GetAdjustedTime() - 24 * 60 * 60) && !blockHash.IsNull())
        return blockHash;

    CBlockHeader block;
    block.nVersion        = nVersion;
    block.hashPrevBlock   = hashPrev;
    block.hashMerkleRoot  = hashMerkleRoot;
    block.nTime           = nTime;
    block.nBits           = nBits;
    block.nNonce          = nNonce;

    const_cast<CDiskBlockIndex*>(this)->blockHash = block.GetHash();

    return blockHash;
}

CBlockLocator::CBlockLocator(uint256 hashBlock)
{
    BlockMap::iterator mi = mapBlockIndex.find(hashBlock);
    if (mi != mapBlockIndex.end())
        Set(mi->second);
}

void CBlockLocator::Set(const CBlockIndex* pindex)
{
    vHave.clear();
    int nStep = 1;
    while (pindex)
    {
        vHave.push_back(pindex->GetBlockHash());

        // Exponentially larger steps back
        for (int i = 0; pindex && i < nStep; i++)
            pindex = pindex->pprev;
        if (vHave.size() > 10)
            nStep *= 2;
    }
    vHave.push_back((Params().IsMockableChain() ? hashGenesisBlockRegTest : !OnTestnet() ? hashGenesisBlock : hashGenesisBlockTestNet));
}

int CBlockLocator::GetDistanceBack()
{
    // Retrace how far back it was in the sender's branch
    int nDistance = 0;
    int nStep = 1;
    for (auto const& hash : vHave)
    {
        BlockMap::iterator mi = mapBlockIndex.find(hash);
        if (mi != mapBlockIndex.end())
        {
            CBlockIndex* pindex = mi->second;
            if (pindex->IsInMainChain())
                return nDistance;
        }
        nDistance += nStep;
        if (nDistance > 10)
            nStep *= 2;
    }
    return nDistance;
}

CBlockIndex* CBlockLocator::GetBlockIndex()
{
    // Find the first block the caller has in the main chain
    for (auto const& hash : vHave)
    {
        BlockMap::iterator mi = mapBlockIndex.find(hash);
        if (mi != mapBlockIndex.end())
        {
            CBlockIndex* pindex = mi->second;
            if (pindex->IsInMainChain())
                return pindex;
        }
    }
    return pindexGenesisBlock;
}

uint256 CBlockLocator::GetBlockHash()
{
    // Find the first block the caller has in the main chain
    for (auto const& hash : vHave)
    {
        BlockMap::iterator mi = mapBlockIndex.find(hash);
        if (mi != mapBlockIndex.end())
        {
            CBlockIndex* pindex = mi->second;
            if (pindex->IsInMainChain())
                return hash;
        }
    }
    return (Params().IsMockableChain() ? hashGenesisBlockRegTest : !OnTestnet() ? hashGenesisBlock : hashGenesisBlockTestNet);
}

int CBlockLocator::GetHeight()
{
    CBlockIndex* pindex = GetBlockIndex();
    if (!pindex)
        return 0;
    return pindex->nHeight;
}
