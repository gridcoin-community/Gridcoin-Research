// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2013 The NovaCoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "amount.h"
#include "consensus/merkle.h"
#include "consensus/tx_verify.h"
#include "txdb.h"
#include "node/shutdown.h"
#include "miner.h"
#include "node/chainman.h"
#include "gridcoin/beacon.h"
#include "gridcoin/cpid.h"
#include "gridcoin/claim.h"
#include "gridcoin/mrc.h"
#include "gridcoin/contract/contract.h"
#include "gridcoin/autogreylist.h"
#include "gridcoin/quorum.h"
#include "gridcoin/researcher.h"
#include "gridcoin/staking/difficulty.h"
#include "gridcoin/staking/kernel.h"
#include "gridcoin/voting/vote.h"
#include "gridcoin/consensus/block_rewards.h"
#include "gridcoin/staking/reward.h"
#include "gridcoin/staking/status.h"
#include "gridcoin/tally.h"
#include "policy/policy.h"
#include "policy/fees.h"
#include "random.h"
#include "util.h"
#include "util/threadnames.h"
#include "validation.h"
#include "wallet/staking_signer.h"
#include "wallet/wallet.h"
#include "txmempool.h"

#include <memory>
#include <algorithm>

using namespace std;

//
// Gridcoin Miner
//

unsigned int nMinerSleep;
CAmount nMinerMinTxFee = -1;  // -1: -mintxfee unset, use GetBaseFee

// Non-release-build staking cripple; see miner.h. Extracted from the former
// util.h global. Set from init (AppInit2, mainnet gating).
static bool fDevbuildCripple = false;
bool GetDevbuildCripple() { return fDevbuildCripple; }
void SetDevbuildCripple(bool crippled) { fDevbuildCripple = crippled; }

// Constant stuff for coinbase transactions we create (moved from main.cpp,
// issue #3125 C9; declared in miner.h):
CScript COINBASE_FLAGS;

std::atomic<int> g_stakelimit_height{0};

int32_t ComputeBlockVersion(int height)
{
    // Block version transition ladder. Handling for versions prior to v13 was
    // removed because no block of an earlier version than v13 can be staked
    // now; below the v13 gate we still stamp 12 for completeness. The final
    // rung returns CBlock::CURRENT_VERSION rather than a literal 15 so the
    // miner default tracks any future CURRENT_VERSION bump (see the header and
    // issue #3121). This must stay in lockstep with the AcceptBlock version
    // lower bound in validation.cpp.
    if (!IsV13Enabled(height)) {
        return 12;
    } else if (!IsV14Enabled(height)) {
        return 13;
    } else if (!IsV15Enabled(height)) {
        return 14;
    }

    return CBlock::CURRENT_VERSION;
}

//! \brief The miner's token for the staking accessor.
//!
//! Defined and used only in this file; test/lint/lint-staking-key-access.py
//! fails if it appears anywhere else. With it the miner reaches the keys that
//! sign its coinstake, its block and its research reward claims while the
//! wallet is unlocked for staking only.
StakingKeyAccess MinerStakingKeyAccess()
{
    return StakingKeyAccess();
}

namespace {
class COrphan
{
public:
    const CTransaction* ptx;
    set<uint256> setDependsOn;
    //! The fee and size it enters the candidate heap with once its parents are in.
    FeeRate rate;

    COrphan(const CTransaction* ptxIn)
    {
        ptx = ptxIn;
    }

};

//! A transaction waiting for a place in the block. The heap pops the greatest
//! first: the highest fee rate, compared exactly (FeeRate), and between equal
//! rates the lower transaction hash, so that ties come out in the same order on
//! every run. "Lower" is uint256's operator<, a memcmp of the hash's bytes in
//! memory order, which is not the order of the hex strings shown in logs and by
//! RPC. The double rate this replaced broke ties on the transactions' addresses
//! in memory.
struct BlockCandidate
{
    FeeRate rate;
    uint256 hash;
    const CTransaction* tx = nullptr;

    bool operator<(const BlockCandidate& other) const
    {
        if (rate < other.rate) return true;
        if (other.rate < rate) return false;

        return other.hash < hash;
    }
};
} // anonymous namespace

bool TrySignClaim(
    CWallet* pwallet,
    GRC::Claim& claim,
    const CBlock& block,
    const bool dry_run) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // lock needs to be taken on pwallet here.
    LOCK(pwallet->cs_wallet);

    const GRC::CpidOption cpid = claim.m_mining_id.TryCpid();

    if (!cpid) {
        return true; // Skip beacon signature for non-crunchers.
    }

    const GRC::BeaconOption beacon = GRC::GetBeaconRegistry().Try(*cpid);

    if (!beacon) {
        return error("%s: No active beacon", __func__);
    }

    if (beacon->Expired(block.nTime)) {
        return error("%s: Beacon expired", __func__);
    }

    CKey beacon_key;

    if (!pwallet->GetKeyForStaking(beacon->m_public_key.GetID(), beacon_key, MinerStakingKeyAccess())) {
        return error("%s: Missing beacon private key", __func__);
    }

    if (!beacon_key.IsValid()) {
        return error("%s: Invalid beacon key", __func__);
    }

    // CreateGridcoinReward() calls this function to test that we can actually
    // sign the claim before finalizing the research reward claim:
    //
    if (dry_run) {
        return true;
    }

    if (!claim.Sign(beacon_key, block.hashPrevBlock, block.vtx[1])) {
        return error("%s: Signature failed. Check beacon key", __func__);
    }

    LogPrint(BCLog::LogFlags::MINER,
             "%s: Signed for CPID %s and block hash %s with signature %s",
             __func__,
             cpid->ToString(),
             block.hashPrevBlock.ToString(),
             HexStr(claim.m_signature));

    return true;
}

// This is in anonymous namespace because it is only to be used by miner code here in this file.
bool CreateMRCRewards(CMutableTransaction& mtxCoinbase, CMutableTransaction& mtxCoinstake,
                      CBlock &blocknew, std::map<GRC::Cpid, std::pair<uint256, GRC::MRC>>& mrc_map,
                      std::map<GRC::Cpid, uint256>& mrc_tx_map, CAmount& reward, uint32_t& claim_contract_version,
                      GRC::Claim& claim, CWallet* pwallet) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    std::vector<CTxOut> mrc_outputs;

    // coinstake.vout size should be 2 at this point. If not something is really wrong so assert immediately.
    assert(mtxCoinstake.vout.size() == 2);

    CAmount mrc_rewards = 0;
    CAmount staker_fees = 0;
    CAmount foundation_fees = 0;

    // Note that GetMRCOutputLimit handles the situation where FoundationSideStakeAllocation.IsNonZero is false or true.
    unsigned int output_limit = GetMRCOutputLimit(blocknew.nVersion, false);

    if (output_limit > 0) {
        Fraction foundation_fee_fraction = FoundationSideStakeAllocation();

        LogPrint(BCLog::LogFlags::MINER, "INFO: %s: output_limit = %u", __func__, output_limit);

        // We do not need to validate the MRCs here because that was already done in CreateRestOfTheBlock. This also means
        // that the mrc tx hashes have been validated and the mrc_last_pindex matches the pindexPrev here (the head of the
        // chain from the miner's point of view).

        LogPrint(BCLog::LogFlags::MINER, "INFO: %s: mrc_map size = %u", __func__, mrc_map.size());

        for (const auto& iter : mrc_map) {
            GRC::Cpid cpid = iter.first;
            const uint256& tx_hash = iter.second.first;
            const GRC::MRC& mrc = iter.second.second;

            // This really had better be the head of the chain.
            CBlockIndex* mrc_index = mapBlockIndex[mrc.m_last_block_hash];

            LogPrint(BCLog::LogFlags::MINER, "INFO: %s: mrc_index.GetBlockHash() = %s",
                     __func__, mrc_index->GetBlockHash().GetHex());

            const GRC::BeaconOption beacon = GRC::GetBeaconRegistry().TryActive(cpid, mrc_index->nTime);

            if (beacon && mrc_outputs.size() <= output_limit) {
                CTxDestination beacon_address = beacon->GetAddress();
                CScript script_beacon_key;
                script_beacon_key.SetDestination(beacon_address);

                // The net reward paid to the MRC beacon address is the requested research subsidy (reward)
                // minus the fees for the MRC.
                CAmount reward = mrc.m_research_subsidy - mrc.m_fee;

                if (reward) {
                    mrc_outputs.push_back(CTxOut(reward, script_beacon_key));
                    mrc_rewards += reward;
                }

                if (foundation_fee_fraction.IsNonZero()) {
                    CAmount foundation_fee = mrc.m_fee * foundation_fee_fraction.GetNumerator()
                                                       / foundation_fee_fraction.GetDenominator();
                    CAmount staker_fee = mrc.m_fee - foundation_fee;

                    // Accumulate the fees
                    foundation_fees += foundation_fee;
                    staker_fees += staker_fee;
                } else {
                    staker_fees += mrc.m_fee;
                }

                // Put the cpid and tx_hash in the mrc_tx_map to record in the claim. These inserts MUST succeed because
                // of the insurance of uniqueness on CPID that has already been done prior to calling this function.
                mrc_tx_map[cpid] = tx_hash;

                LogPrint(BCLog::LogFlags::VERBOSE, "INFO: %s: mrc %u validated: m_client_version = %u, m_fee = %s, "
                                                   "m_last_block_hash = %s, m_mining_id = %s, m_organization = %s, "
                                                   "m_research_subsidy = %s, m_version = %u, mrc_reward on coinstake = %s, "
                                                   "total mrc rewards on coinstake = %s, "
                                                   "mrc fees = %s, mrc staker_fees = %s, mrc foundation fees = %s",
                         __func__,
                         mrc_outputs.size(),
                         mrc.m_client_version,
                         FormatMoney(mrc.m_fee),
                         mrc.m_last_block_hash.GetHex(),
                         mrc.m_mining_id.ToString(),
                         mrc.m_organization,
                         FormatMoney(mrc.m_research_subsidy),
                         mrc.m_version,
                         FormatMoney(reward),
                         FormatMoney(mrc_rewards),
                         FormatMoney(staker_fees + foundation_fees),
                         FormatMoney(staker_fees),
                         FormatMoney(foundation_fees));

            } // valid beacon
        } // mrc_map iteration

        // Now that the MRC outputs are created, add the fees to the staker to the coinstake output 1 value.
        mtxCoinstake.vout[1].nValue += staker_fees;

        // Increment the reward parameter to include the staker_fees. This is important for mandatory sidestakes later.
        reward += staker_fees;

        if (foundation_fees > 0) {
            // TODO: Make foundation address a defaulted but protocol overridable parameter.

            CScript script_foundation_key;
            script_foundation_key.SetDestination(FoundationSideStakeAddress());

            // Put the foundation "sidestake" (MRC fees to the foundation) on the coinstake.
            mtxCoinstake.vout.push_back(CTxOut(foundation_fees, script_foundation_key));
        }

        // Put the MRC payments on the coinstake.
        mtxCoinstake.vout.insert(mtxCoinstake.vout.end(), mrc_outputs.begin(), mrc_outputs.end());

        // Put the mrc_tx_map in the claim
        claim.m_mrc_tx_map = mrc_tx_map;
    }

    // Do a dry run for the claim signature to ensure that we can sign for a
    // researcher claim. We generate the final signature when signing all of
    // the block:
    //
    if (!TrySignClaim(pwallet, claim, blocknew, true)) {
        error("%s: Failed to sign researcher claim. Staking as non-cruncher", __func__);

        // CreateGridcoinReward added the research subsidy to both the coinstake output and the reward, and
        // SplitCoinStakeOutput sizes the sidestakes from the reward, so the subsidy comes off both.
        mtxCoinstake.vout[1].nValue -= claim.m_research_subsidy;
        reward -= claim.m_research_subsidy;
        claim.m_mining_id = GRC::MiningId::ForNoncruncher();
        claim.m_research_subsidy = 0;
        claim.m_magnitude = 0;
    }

    LogPrint(BCLog::LogFlags::VERBOSE, "INFO %s: for %s mint %s magnitude %d Research %s, CBR %s, MRC fees to staker %s, "
                                       "MRC fees to foundation %s, MRC rewards %s",
             __func__,
             claim.m_mining_id.ToString(),
             FormatMoney(claim.m_research_subsidy + claim.m_block_subsidy + staker_fees),
             claim.m_magnitude,
             FormatMoney(claim.m_research_subsidy),
             FormatMoney(claim.m_block_subsidy),
             FormatMoney(staker_fees),
             FormatMoney(foundation_fees),
             FormatMoney(mrc_rewards));

    // Now the claim is complete. Put on the coinbase.
    mtxCoinbase.vContracts.emplace_back(GRC::MakeContract<GRC::Claim>(
                                            claim_contract_version,
                                            GRC::ContractAction::ADD,
                                            std::move(claim)));

    return true;
}

// TODO: Move other functions in the miner that should be intentionally non-exportable to this namespace. That will end
// up being most...
//} // anonymous namespace

// CreateRestOfTheBlock: collect transactions into block and fill in header
bool CreateRestOfTheBlock(CBlock &block, CMutableTransaction& mtxCoinbase,
                          const CMutableTransaction& mtxCoinstake, CBlockIndex* pindexPrev,
                          std::map<GRC::Cpid, std::pair<uint256, GRC::MRC>>& mrc_map,
                          const bool carries_superblock)
{

    int nHeight = pindexPrev->nHeight + 1;

    // This is specifically for BlockValidateContracts. Only the height and the time of the block are filled in:
    // the block rules for contracts depend on the height, and from block version 15 a beacon contract is judged at
    // the time of its block.
    CBlockIndex pindex_contract_validate;
    pindex_contract_validate.nHeight = nHeight;
    pindex_contract_validate.nTime = block.nTime;

    // Create coinbase tx
    mtxCoinbase.nTime = block.nTime;
    mtxCoinbase.vin.resize(1);
    mtxCoinbase.vin[0].prevout.SetNull();
    mtxCoinbase.vout.resize(1);
    // Height first in coinbase required for block.version=2. CheckTransaction
    // requires scriptSig size in [2, 100]; for small heights (1..16) the
    // literal OP_N push is only 1 byte and COINBASE_FLAGS is uninitialized
    // (empty CScript) outside mining-pool builds, so the scriptSig would be a
    // single byte. Pad with OP_0 ONLY when the script would otherwise be < 2
    // bytes; this keeps mainnet/testnet coinbase bytes identical (heights >= 17
    // already push >= 2 bytes) while satisfying the size rule for low regtest
    // heights. The BIP34 height check is a prefix match, so the trailing OP_0
    // does not affect consensus.
    CScript coinbase_script = CScript() << nHeight;
    if (coinbase_script.size() + COINBASE_FLAGS.size() < 2) coinbase_script << OP_0;
    mtxCoinbase.vin[0].scriptSig = coinbase_script + COINBASE_FLAGS;
    assert(mtxCoinbase.vin[0].scriptSig.size() <= 100);
    mtxCoinbase.vout[0].SetEmpty();

    // Note that the coinstake has already been built by CreateCoinStake into mtxCoinstake and passed into this function.
    // There is no point in going through this work to compose a complete block unless CreateCoinStake succeeds. The
    // coinstake has not gone through the split/sidestake process nor have the MRC outputs been added, so there are
    // currently two outputs on the coinstake, the empty one, and the reward return. It will be copied to block.vtx[1]
    // after all mutations are complete. We will need to add a reserved size placeholder for the fully built out
    // coinstake, which will include the non-MRC output limit plus the number of MRC's intended to be bound to the
    // block. This is done below using this size.
    size_t coinstake_output_ser_size = GetSerializeSize(mtxCoinstake.vout[1], SER_NETWORK, PROTOCOL_VERSION);

    // We need this to detect an MRC in the mempool that is from the staker (i.e. the staker is a researcher with an active
    // beacon). This could happen if they send an MRC and then stake right after.
    const GRC::ResearcherPtr researcher = GRC::Researcher::Get();
    const GRC::CpidOption cpid = researcher->Id().TryCpid();

    // This boolean will be used to ensure that there is only one mandatory sidestake transaction bound into a block. This
    // in combination with the transaction level validation for the maximum mandatory allocation perfects that rule.
    bool mandatory_sidestake_bound = false;

    // The addresses the MRCs bound so far are paid at (GRC::MRCPaidAtNewAddress).
    std::set<CTxDestination> mrc_addresses;

    // Largest block you're willing to create:
    unsigned int nBlockMaxSize = gArgs.GetArg("-blockmaxsize", MAX_BLOCK_SIZE_GEN/2);
    // Limit to between 1K and MAX_BLOCK_SIZE-1K for sanity:
    nBlockMaxSize = std::clamp<unsigned int>(nBlockMaxSize, 1000, MAX_BLOCK_SIZE - 1000);

    // Fee-per-kilobyte amount considered the same as "free"
    // Be careful setting this: if you set it to zero then
    // a transaction spammer can cheaply fill blocks using
    // 0-satoshi-fee transactions. It should be set above the real
    // cost to you of processing a transaction.
    //
    // When -mintxfee is unset the floor is GetBaseFee of the COINBASE, not of
    // each candidate. That is only equivalent because AcceptToMemoryPool
    // rejects nVersion < 2, so every mempool transaction carries the same x10
    // multiplier the default-constructed coinbase does. If that ever stops
    // holding, take the base fee per candidate instead.
    int64_t nMinTxFee = nMinerMinTxFee >= 0
            ? nMinerMinTxFee
            : GetBaseFee(CTransaction(mtxCoinbase));

    // Collect memory pool transactions into the block
    int64_t nFees = 0;
    {
        LOCK2(cs_main, mempool.cs);
        CTxDB txdb("r");

        // Priority order to process transactions
        list<COrphan> vOrphan; // list memory doesn't move
        map<uint256, vector<COrphan*> > mapDependers;

        // This vector will be sorted into a priority queue:
        std::vector<BlockCandidate> vecPriority;
        vecPriority.reserve(mempool.mapTx.size());

        Fraction foundation_fee_fraction = FoundationSideStakeAllocation();

        for (const auto& [_, entry] : mempool.mapTx)
        {
            const CTransaction& tx = entry.GetTx();
            // Finality is judged at the block's own time, as AcceptBlock judges it.
            if (tx.IsCoinBase() || tx.IsCoinStake() || !IsFinalTx(tx, nHeight, block.GetBlockTime()))
                continue;

            // Double-check that contracts pass contextual validation again so
            // that we don't include a transaction that disrupts validation of
            // the block. Note that this is especially important now that there
            // are block level rules that cannot be checked for transactions
            // that are just in the mempool. Note that the block level rules
            // currently implemented depend on the block's height and time only,
            // so the pindex_contract_validate has only those filled out.
            //
            int DoS = 0; // Unused here.
            if (!tx.GetContracts().empty() && !GRC::BlockValidateContracts(&pindex_contract_validate, tx, DoS)) {
                LogPrint(BCLog::LogFlags::MINER,
                    "%s: contract failed contextual validation. Skipped tx %s",
                    __func__,
                    tx.GetHash().ToString());

                continue;
            }

            // A claim rides in the coinbase, so one here would make this block
            // invalid under v15 rules. Contract dispatch does not screen it --
            // CLAIM has no handler and falls to the permissive one -- so the
            // check above passes it.
            //
            // The mempool refuses these once v15 is live, but this cannot rely
            // on that: a transaction accepted before the activation height is
            // still sitting there afterwards. Dropping it costs nothing; keeping
            // it costs the whole block.
            if (IsV15Enabled(nHeight)) {
                bool claim_outside_coinbase = false;

                for (const auto& contract : tx.GetContracts()) {
                    if (contract.m_type == GRC::ContractType::CLAIM) {
                        claim_outside_coinbase = true;
                        break;
                    }
                }

                if (claim_outside_coinbase) {
                    LogPrint(BCLog::LogFlags::MINER,
                        "%s: claim contract outside the coinbase. Skipped tx %s",
                        __func__,
                        tx.GetHash().ToString());

                    continue;
                }

                // From v15 a vote is linked only from a block after its poll's block. A vote spends none of its
                // poll's outputs, so nothing else orders it after its poll. A vote whose poll is still pooled waits
                // for a block after the poll's. One whose poll the pool does not hold is mined as before, so
                // nothing is stranded in the pool.
                bool vote_for_pooled_poll = false;

                for (const auto& contract : tx.GetContracts()) {
                    if (contract.m_type == GRC::ContractType::VOTE && contract.m_version >= 2
                        && mempool.mapTx.count(contract.SharePayloadAs<GRC::Vote>()->m_poll_txid)) {
                        vote_for_pooled_poll = true;
                        break;
                    }
                }

                if (vote_for_pooled_poll) {
                    LogPrint(BCLog::LogFlags::MINER,
                        "%s: vote for a poll still in the memory pool. Skipped tx %s",
                        __func__,
                        tx.GetHash().ToString());

                    continue;
                }
            }

            // The same argument, for the same reason, about MESSAGE contracts.
            // They are rejected from the disable height, contract dispatch does
            // not screen them either -- MESSAGE has no registry handler and falls
            // to the permissive one, exactly as CLAIM does -- and the mempool
            // cannot be relied on to have kept them out.
            //
            // This is belt and braces rather than the primary containment, and
            // deliberately so. AcceptToMemoryPool now evaluates contracts at the
            // height of the block a transaction would ENTER (validation.h), so one
            // carrying a MESSAGE contract is admitted only while the tip is at
            // disable_height - 2 or lower -- and such a transaction is still valid
            // for the next block, so it can be mined normally. If it is not,
            // connecting that block runs the sweep in ReorganizeChain, which
            // retires it before any template at or above the disable height is
            // built. Both of those have to hold for this guard to be unreachable,
            // and the cost of being wrong is that the staker loses the block for
            // someone else's transaction, so the check stays.
            if (!IsMessageContractEnabled(nHeight)) {
                bool has_message_contract = false;

                for (const auto& contract : tx.GetContracts()) {
                    if (contract.m_type == GRC::ContractType::MESSAGE) {
                        has_message_contract = true;
                        break;
                    }
                }

                if (has_message_contract) {
                    LogPrint(BCLog::LogFlags::MINER,
                        "%s: message contract disabled at this height. Skipped tx %s",
                        __func__,
                        tx.GetHash().ToString());

                    continue;
                }
            }

            COrphan* porphan = nullptr;
            int64_t nTotalIn = 0;
            bool fMissingInputs = false;

            for (auto const& txin : tx.vin)
            {
                // Read prev transaction
                CTransaction txPrev;
                CTxIndex txindex;

                LogPrint(BCLog::LogFlags::NOISY, "Enumerating tx %s ",tx.GetHash().GetHex());

                if (!ReadTxFromDisk(txPrev, txdb, txin.prevout, txindex))
                {
                    // This should never happen; all transactions in the memory
                    // pool should connect to either transactions in the chain
                    // or other transactions in the memory pool.
                    if (!mempool.mapTx.count(txin.prevout.hash))
                    {
                        LogPrintf("ERROR: mempool transaction missing input");

                        fMissingInputs = true;
                        if (porphan) vOrphan.pop_back();

                        break;
                    }

                    // Has to wait for dependencies
                    if (!porphan)
                    {
                        // Use list for automatic deletion
                        vOrphan.push_back(COrphan(&tx));
                        porphan = &vOrphan.back();
                        LogPrint(BCLog::LogFlags::NOISY, "Orphan tx %s ",tx.GetHash().GetHex());
                    }
                    porphan->setDependsOn.insert(txin.prevout.hash);
                    nTotalIn += mempool.mapTx.at(txin.prevout.hash).GetTx().vout[txin.prevout.n].nValue;

                    continue;
                }
                int64_t nValueIn = txPrev.vout[txin.prevout.n].nValue;
                nTotalIn += nValueIn;
            }
            if (fMissingInputs) continue;

            // Register the candidate with each pooled parent it waits for.
            if (porphan)
            {
                for (const uint256& parent_hash : porphan->setDependsOn)
                {
                    mapDependers[parent_hash].push_back(porphan);
                }
            }

            unsigned int nTxSize = ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION);

            // This is a more accurate fee-per-kilobyte than is used by the client code, because the
            // client code rounds up the size to the nearest 1K. That's good, because it gives an
            // incentive to create smaller transactions.
            CAmount total_fee = nTotalIn - tx.GetValueOut();
            if (!tx.vContracts.empty() && tx.vContracts[0].m_type == GRC::ContractType::MRC) {
                const auto& mrc = *tx.vContracts[0].SharePayloadAs<GRC::MRC>();

                total_fee += mrc.m_fee - mrc.m_fee * foundation_fee_fraction.GetNumerator()
                                                   / foundation_fee_fraction.GetDenominator();
            }
            const FeeRate rate{total_fee, nTxSize};

            if (porphan)
            {
                porphan->rate = rate;
            }
            else
            {
                vecPriority.push_back(BlockCandidate{rate, tx.GetHash(), &tx});
            }
        }

        // Collect transactions into block
        map<uint256, CTxIndex> mapTestPool;

        // block versions up through v11...
        uint64_t nBlockSize = 1000;

        // If block v12+, start with the size of the block before the rest of the transactions are added plus a correction
        // (reserve) for the output limit for splitting/sidestaking part - note there are 2 outputs already on the coinstake.
        if (block.nVersion >= 12) {
            nBlockSize = GetSerializeSize(block, SER_NETWORK, PROTOCOL_VERSION)
                    + (GetCoinstakeOutputLimit(block.nVersion)
                       - GetMRCOutputLimit(block.nVersion, true)
                       - 2) * coinstake_output_ser_size;
        }

        int nBlockSigOps = 100;
        unsigned int nMinTxFeeRejected = 0;

        std::make_heap(vecPriority.begin(), vecPriority.end());

        while (!vecPriority.empty())
        {
            // Take highest priority transaction off the priority queue:
            const FeeRate rate = vecPriority.front().rate;
            const CTransaction& tx = *vecPriority.front().tx;

            std::pop_heap(vecPriority.begin(), vecPriority.end());
            vecPriority.pop_back();

            // Size limits
            unsigned int nTxSize = ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION);

            if (nBlockSize + nTxSize >= nBlockMaxSize)
            {
                LogPrintf("Tx size too large for tx %s blksize %" PRIu64 ", tx size %" PRId64,
                          tx.GetHash().GetHex(), nBlockSize, nTxSize);
                continue;
            }

            // Fee-rate floor from -mintxfee. Both sides are satoshi per 1000
            // bytes -- see the "Fee-per-kilobyte amount considered the same as
            // free" comment where nMinTxFee is set -- not absolute amounts.
            //
            // Restored here: 1421209a0 removed the free-transaction path and
            // with it the only read of nMinTxFee, so the option went on being
            // parsed from -mintxfee while nothing consumed it.
            //
            // At the default (GetBaseFee, 100000 sat/KB) this rejects nothing.
            // Relay already requires (1 + bytes/1000) * MIN_TX_FEE * 10, and
            // over every size AcceptToMemoryPool admits -- 1 to
            // MAX_STANDARD_TX_SIZE-1, IsStandardTx being unconditional on that
            // path -- the resulting rate stays above the floor. The margin is
            // thinnest at the top: 100001 sat/KB at 99999 bytes, i.e. 1 sat/KB.
            // The floor bites only when an operator raises the option.
            //
            // The check compares the candidate's exact FeeRate with the floor as
            // a FeeRate over 1000 bytes, the same comparison the heap ranks by.
            // As a double, a rate exactly at a raised floor could come out below
            // it: 137751 sat over 340 bytes is exactly 405150 sat/KB, yet with
            // 64-bit doubles (x86_64, ARM) it came out just under 405150. (The
            // x87 unit of 32-bit x86 happens to get exactly 405150 there; it
            // misrounds other pairs.) The option is a floor, so paying exactly
            // the floor must pass. fees_tests pins that pair.
            //
            // Note this is stricter than the pre-1421209a0 check, which also
            // required (nBlockSize + nTxSize >= nBlockMinSize) and so left a
            // free area at the front of the block. nBlockMinSize went with the
            // free-transaction path; the floor is unconditional now, which is
            // what -mintxfee's documented meaning describes.
            if (rate < FeeRate{nMinTxFee, 1000})
            {
                ++nMinTxFeeRejected;

                LogPrint(BCLog::LogFlags::NOISY,
                         "Not including tx %s: fee %" PRId64 " sat over %u bytes is below -mintxfee %" PRId64 " sat/KB",
                         tx.GetHash().GetHex(), rate.fee, rate.size, nMinTxFee);
                continue;
            }

            // Legacy limits on sigOps:
            unsigned int nTxSigOps = GetLegacySigOpCount(tx);
            if (nBlockSigOps + nTxSigOps >= MAX_BLOCK_SIGOPS)
            {
                continue;
            }

            // Timestamp limit
            if (tx.nTime >  block.nTime)
            {
                continue;
            }

            // Transaction fee
            CAmount nMinFee = GetMinFee(tx, nBlockSize, GMF_BLOCK);

            // Connecting shouldn't fail due to dependency on other memory pool transactions
            // because we're already processing them in order of dependency
            map<uint256, CTxIndex> mapTestPoolTmp(mapTestPool);
            MapPrevTx mapInputs;
            bool fInvalid;
            CValidationState miner_state;
            if (!FetchInputs(tx, miner_state, txdb, mapTestPoolTmp, false, true, mapInputs, fInvalid))
            {
                LogPrint(BCLog::LogFlags::NOISY, "Unable to fetch inputs for tx %s ", tx.GetHash().GetHex());
                continue;
            }

            CAmount nTxFees = GetValueIn(tx, mapInputs) - tx.GetValueOut();
            if (nTxFees < nMinFee)
            {
                LogPrint(BCLog::LogFlags::NOISY,
                         "Not including tx %s  due to TxFees of %" PRId64 ", bare min fee is %" PRId64,
                         tx.GetHash().GetHex(), nTxFees, nMinFee);

                // continue, not break. This compares an ABSOLUTE fee against
                // an absolute threshold while the heap is ordered by fee RATE
                // (FeeRate), and the two orders are not the same: a larger
                // transaction popped later, at a lower rate, can pay more in
                // total than this one and clear a threshold this one missed.
                //
                // The heap is not globally descending either. An orphan is
                // pushed onto it mid-loop when its parent is included (see
                // mapDependers below), so a transaction entering after this
                // point can outrank everything already popped.
                //
                // The "sorted by fee" justification for breaking belonged to
                // the fee-RATE check that 1421209a0 deleted, not to this one;
                // it came along with the edit and has been wrong since.
                continue;
            }

            nTxSigOps += GetP2SHSigOpCount(tx, mapInputs);
            if (nBlockSigOps + nTxSigOps >= MAX_BLOCK_SIGOPS)
            {
                LogPrint(BCLog::LogFlags::NOISY, "Not including tx %s due to exceeding max sigops of %d, sigops is %d",
                    tx.GetHash().GetHex(), (nBlockSigOps+nTxSigOps), MAX_BLOCK_SIGOPS);
                continue;
            }

            if (!ConnectInputs(tx, miner_state, txdb, mapInputs, mapTestPoolTmp, CDiskTxPos(1,1,1), pindexPrev, false, true))
            {
                LogPrint(BCLog::LogFlags::NOISY, "Unable to connect inputs for tx %s ",tx.GetHash().GetHex());
                continue;
            }

            // BIP68: Skip transactions that don't satisfy sequence locks when v14 is active.
            if (IsV14Enabled(nHeight) && !CheckSequenceLocks(tx, 0, pindexPrev)) {
                LogPrint(BCLog::LogFlags::NOISY, "Not including tx %s due to unsatisfied sequence locks",
                         tx.GetHash().GetHex());
                continue;
            }

            // Non-mrc transactions set ignore_transaction to false;
            bool ignore_transaction = false;

            if (!tx.GetContracts().empty()) {
                // By protocol for mrc requests, there can only be one contract on the transaction.
                const GRC::Contract& contract = tx.GetContracts()[0];

                if (contract.m_type == GRC::ContractType::MRC) {
                    // for mrc the default is to ignore the transaction in the mempool, unless it meets all the
                    // conditions for binding into the block and the claim.
                    ignore_transaction = true;

                    // If we have reached the MRC output limit then don't include transactions with MRC contracts in the
                    // mrc_map. The intended foundation sidestake (if active) is excluded from the output limit here,
                    // because that slot will be used in a sidestake of the fees to the foundation rather than an MRC
                    // transaction output.
                    //
                    // A block that carries a superblock pays no MRC (GRC::BlockMayPayMRCs), a rule block validation
                    // also applies from block version 15, so none is bound to one.
                    if (GRC::BlockMayPayMRCs(carries_superblock)
                        && mrc_map.size() < GetMRCOutputLimit(block.nVersion, false)) {

                        GRC::MRC mrc = contract.CopyPayloadAs<GRC::MRC>();

                        // This check as to whether CpidOption actually points to a valid Cpid should not be
                        // strictly necessary, because of the validation done on AcceptToMemoryPool, but is included
                        // here anyway for safety.
                        if (const GRC::CpidOption mrc_cpid = mrc.m_mining_id.TryCpid()) {
                            // To insert an mrc into the claim mrc_map, the mrc_cpid must be a cpid, the mrc_cpid must
                            // not be the same as the stakers cpid, the cpid must be unique (i.e. the same cpid cannot
                            // have more than one MRC per block), and the MRC must validate. This prevents the situation
                            // where a researcher is staking and trying to process an MRC sent from themselves just before.
                            // The first two are GRC::MRCEligibleForClaim, which block validation also applies from block
                            // version 15. The staker's cpid stands for the claim's here: the claim names it, or names no
                            // CPID if the staker falls back to a non-cruncher claim, and then this is only stricter.
                            // MRCEligibleForClaim also passes over an MRC whose fee leaves the foundation no share.
                            // The below also ensures that only the highest priority mrc in the mempool get processed
                            // for unique cpids, although the one MRC per cpid is also enforced in the AcceptToMemoryPool.
                            // Overflow mrc transactions beyond the output limit will also be ignored.
                            if (GRC::MRCEligibleForClaim(cpid, mrc) && ValidateMRC(pindexPrev, mrc)) {
                                // A block's MRCs are paid at different addresses, a rule block validation also
                                // applies from block version 15. ValidateMRC() found the beacon active at this time.
                                // The address is recorded only for an MRC that is bound, so the first mrc
                                // transaction for the cpid is looked for before the address is.
                                const GRC::BeaconOption mrc_beacon = GRC::GetBeaconRegistry().TryActive(
                                    *mrc_cpid, pindexPrev->nTime);

                                // Here the insert form instead of [] is used, because we want to use the first
                                // mrc transaction in the mempool for a given cpid in mrc fee order, not the last
                                // for the available slots for mrc. Note that AcceptToMemoryBlock now also enforces
                                // uniqueness of transactions in the mempool for each CPID.
                                if (mrc_beacon
                                    && mrc_map.find(*mrc_cpid) == mrc_map.end()
                                    && GRC::MRCPaidAtNewAddress(mrc_addresses, mrc_beacon->GetAddress())
                                    && mrc_map.insert(make_pair(*mrc_cpid, make_pair(tx.GetHash(), mrc))).second) {
                                    // If an entry was successfully inserted into the mrc_map, adjust the block size upward
                                    // by the size of one coinstake output, because there will be one output added per
                                    // mrc entry in this map later in CreateMRCRewards.
                                    nBlockSize += coinstake_output_ser_size;

                                    ignore_transaction = false;
                                }
                            }
                        } //TryCpid()
                    } // output limit
                } // contract type is MRC

                // If a mandatory sidestake contract has not already been bound into the block, then set mandatory_sidestake_bound
                // to true. The ignore_transaction flag is still false, so this mandatory sidestake contract will be bound into the
                // block. Any more mandatory sidestakes in the transaction loop will be ignored because the mandatory_sidestake_bound
                // will be set to true in the second and succeeding iterations in the loop.
                if (contract.m_type == GRC::ContractType::SIDESTAKE) {
                    if (!mandatory_sidestake_bound) {
                        mandatory_sidestake_bound = true;
                    } else {
                        ignore_transaction = true;
                    }
                } // contract type is SIDESTAKE
            } // contracts not empty

            if (ignore_transaction) continue;

            mapTestPoolTmp[tx.GetHash()] = CTxIndex(CDiskTxPos(1,1,1), tx.vout.size());
            swap(mapTestPool, mapTestPoolTmp);

            block.vtx.push_back(tx);
            nBlockSize += nTxSize;
            nBlockSigOps += nTxSigOps;
            nFees += nTxFees;

            if (LogInstance().WillLogCategory(BCLog::LogFlags::NOISY) || gArgs.GetBoolArg("-printpriority"))
            {
                LogPrintf("fee %" PRId64 " sat over %u bytes txid %s",
                       rate.fee, rate.size, tx.GetHash().ToString());
            }

            // Add transactions that depend on this one to the priority queue
            uint256 hash = tx.GetHash();
            if (mapDependers.count(hash))
            {
                for (auto& porphan : mapDependers[hash])
                {
                    if (!porphan->setDependsOn.empty())
                    {
                        porphan->setDependsOn.erase(hash);
                        if (porphan->setDependsOn.empty())
                        {
                            vecPriority.push_back(BlockCandidate{porphan->rate, porphan->ptx->GetHash(), porphan->ptx});
                            std::push_heap(vecPriority.begin(), vecPriority.end());
                        }
                    }
                }
            }
        }

        if (nMinTxFeeRejected > 0) {
            LogPrintf("CreateNewBlock(): -mintxfee (%s/KB) excluded %u mempool transaction(s)",
                      FormatMoney(nMinTxFee), nMinTxFeeRejected);
        }

        if (LogInstance().WillLogCategory(BCLog::LogFlags::NOISY) || gArgs.GetBoolArg("-printpriority"))
            LogPrintf("CreateNewBlock(): total size %" PRIu64, nBlockSize);
    }

    //Add fees to coinbase
    mtxCoinbase.vout[0].nValue= nFees;

    // Fill in header
    block.hashPrevBlock  = pindexPrev->GetBlockHash();
    mtxCoinbase.nTime=block.nTime;

    return true;
}


bool CreateCoinStake(CBlock &blocknew, CMutableTransaction& txnew, CKey &key,
    vector<const CWalletTx*> &StakeInputs,
    CWallet &wallet, CBlockIndex* pindexPrev) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    std::string function = __func__;
    function += ": ";

    int64_t CoinWeight;
    arith_uint256 StakeKernelHash;
    int64_t StakeWeightSum = 0;
    int64_t StakeWeightMin = MAX_MONEY;
    int64_t StakeWeightMax = 0;

    bool kernel_found = false;

    //initialize the transaction
    txnew.nTime = GRC::MaskStakeTime(blocknew.nTime);
    txnew.vin.clear();
    txnew.vout.clear();

    // Choose coins to use
    std::vector<StakeCandidate> CoinsToStake;
    GRC::MinerStatus::ErrorFlags error_flag;

    // This will be used to calculate the staking efficiency.
    int64_t balance = 0;

    if (!wallet.SelectCoinsForStaking(txnew.nTime, CoinsToStake, error_flag, balance, true))
    {
        g_miner_status.UpdateLastSearch(
            kernel_found,
            txnew.nTime,
            blocknew.nVersion,
            StakeWeightSum,
            0, // This should be set to zero for an unsuccessful iteration due to no stakeable coins.
            StakeWeightMax,
            GRC::CalculateStakeWeightV8(balance));

        g_miner_status.UpdateCurrentErrors(error_flag);

        LogPrint(BCLog::LogFlags::VERBOSE, "%s: %s", __func__, g_miner_status.FormatErrors());

        return false;
    }

    g_timer.GetTimes(function + "SelectCoinsForStaking", "miner");

    LogPrint(BCLog::LogFlags::MINER, "CreateCoinStake: Staking nTime/16 = %d Bits = %u",
             txnew.nTime/16, blocknew.nBits);

    uint64_t StakeModifier = 0;
    int nHeight_mod = 0;

    if (!GRC::FindStakeModifierRev(StakeModifier, pindexPrev, nHeight_mod)) return false;

    LogPrint(BCLog::LogFlags::MISC, "FindStakeModifierRev(): pindex->nHeight = %i, "
                                    "pindex->nStakeModifier = %" PRId64,
                                    nHeight_mod, StakeModifier);

    // The kernel target before the UTXO weight is the same for every coin.
    const arith_uint320 base_kernel_target = GRC::GetKernelTarget(blocknew.nBits, txnew.nTime, pindexPrev);

    for (const StakeCandidate& candidate : CoinsToStake)
    {
        const CWalletTx &CoinTx = *candidate.tx; //transaction that produced this coin
        const unsigned int CoinTxN = candidate.n; //index of this coin inside it

        CoinWeight = GRC::CalculateStakeWeightV8(CoinTx, CoinTxN);

        StakeKernelHash = UintToArith256(GRC::CalculateStakeHashV8(candidate.block_time, CoinTx, CoinTxN, txnew.nTime,
                                                                   StakeModifier));

        arith_uint320 StakeTarget = base_kernel_target;
        StakeTarget *= arith_uint320(CoinWeight);
        StakeWeightSum += CoinWeight;
        StakeWeightMin = std::min(StakeWeightMin, CoinWeight);
        StakeWeightMax = std::max(StakeWeightMax, CoinWeight);
        // Per-coin detail, computed only when MINER logging is enabled.
        if (LogInstance().WillLogCategory(BCLog::LogFlags::MINER)) {
            const double StakeKernelDiff = GRC::GetBlockDifficulty(StakeKernelHash.GetCompact()) * CoinWeight;

            LogPrintf("CreateCoinStake: V%d Time %d, Bits %u, Weight %" PRId64 "\n"
                      " Stk %72s\n"
                      " Trg %72s\n"
                      " Diff %0.7f of %0.7f",
                      blocknew.nVersion,
                      txnew.nTime,
                      blocknew.nBits,
                      CoinWeight,
                      StakeKernelHash.GetHex(),
                      StakeTarget.GetHex(),
                      StakeKernelDiff,
                      GRC::GetBlockDifficulty(blocknew.nBits));
        }

        if (arith_uint320(StakeKernelHash) <= StakeTarget)
        {
            // Found a kernel
            LogPrintf("CreateCoinStake: Found Kernel");
            vector<valtype> vSolutions;
            txnouttype whichType;
            CScript scriptPubKeyOut;
            CScript scriptPubKeyKernel;
            scriptPubKeyKernel = CoinTx.vout[CoinTxN].scriptPubKey;

            if (!Solver(scriptPubKeyKernel, whichType, vSolutions))
            {
                LogPrintf("CreateCoinStake: failed to parse kernel");
                break;
            }

            if (whichType == TX_PUBKEYHASH) // pay to address type
            {
                // convert to pay to public key type
                if (!wallet.GetKeyForStaking(uint160(vSolutions[0]), key, MinerStakingKeyAccess()))
                {
                    LogPrintf("CreateCoinStake: failed to get key for kernel type = %d", whichType);
                    break;  // unable to find corresponding public key
                }
                scriptPubKeyOut << key.GetPubKey() << OP_CHECKSIG;
            }
            else if (whichType == TX_PUBKEY)  // pay to public key type
            {
                valtype& vchPubKey = vSolutions[0];
                if (!wallet.GetKeyForStaking(Hash160(vchPubKey), key, MinerStakingKeyAccess())
                    || key.GetPubKey() != CPubKey(vchPubKey))
                {
                    LogPrintf("CreateCoinStake: failed to get key for kernel type = %d", whichType);
                    break;  // unable to find corresponding public key
                }

                scriptPubKeyOut = scriptPubKeyKernel;
            }
            else
            {
                LogPrintf("CreateCoinStake: no support for kernel type = %d", whichType);
                break;  // only support pay to public key and pay to address
            }

            txnew.vin.push_back(CTxIn(CoinTx.GetHash(), CoinTxN));
            StakeInputs.push_back(candidate.tx);

            int64_t nCredit = CoinTx.vout[CoinTxN].nValue;

            txnew.vout.push_back(CTxOut(0, CScript())); // First Must be empty
            txnew.vout.push_back(CTxOut(nCredit, scriptPubKeyOut));

            LogPrintf("CreateCoinStake: added kernel type = %d credit = %f", whichType, CoinToDouble(nCredit));

            kernel_found = true;

            break;
        } // if (StakeKernelHash <= StakeTarget)
    } // for (const StakeCandidate& candidate : CoinsToStake)

    g_miner_status.UpdateLastSearch(
        kernel_found,
        txnew.nTime,
        blocknew.nVersion,
        StakeWeightSum,
        StakeWeightMin,
        StakeWeightMax,
        GRC::CalculateStakeWeightV8(balance));

    g_timer.GetTimes(function + "stake UTXO loop", "miner");

    return kernel_found;
}

void SplitCoinStakeOutput(CMutableTransaction& mtxCoinstake, CBlock &blocknew, int64_t &nReward,
    bool &fEnableStakeSplit, bool &fEnableSideStaking,
    int64_t &nMinStakeSplitValue, double &dEfficiency) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // When this function is called, CreateCoinStake and CreateGridcoinReward have already been called
    // and there will be a single coinstake output (besides the empty one) that has the combined stake + research
    // reward. This function does the following...
    // 1. Perform reward payment to specified addresses ("sidestaking") in the following manner...
    //      a. Check if both flags false and if so return with no action.
    //      b. Limit number of outputs based on bv: 3 for <= v9, 8 for v10 & v11, and 10 for >= v12.
    //      c. Pull the nValue from the original output and store locally. (nReward was passed in.)
    //      d. Pop the existing outputs.
    //      e. Validate each address provided for redirection in turn. If valid, create an output of the
    //         reward * the specified percentage at the validated address. Keep a running total of the reward
    //         redirected. If the percentages add up to less than 100%, then the running total will be less
    //         than the original specified reward after pushing up to two reward outputs. Check before each allocation
    //         that 100% will not be exceeded. If there is a residual reward left, then add (nReward - running total)
    //         back to the base coinstake. This also works beautifully if the redirection is disabled, because then
    //         no reward outputs will be created, the accumulated total of redirected rewards will be zero,
    //         and therefore the subtraction will put the entire rewards back on the base coinstake.
    // 2. Perform stake output splitting of remaining value.
    //      a. With the remainder value left which is now the original coinstake minus (rewards outputs pushed
    //         - up to two), call GGetNumberOfStakeOutputs(int64_t nValue, unsigned int nOutputsAlreadyPushed)
    //         to determine how many pieces to split into, limiting to 8 - OutputsAlreadyPushed.
    //      b. SplitCoinStakeOutput will then push the remaining value into the determined number of outputs
    //         of equal size using the original coinstake input address.
    //      c. The outputs will be in the wrong order, so add the empty vout to the end and then reverse
    //         vout.begin() to vout.end() to make sure the empty vout is in [0] position and a coinstake
    //         vout is in the [1] position. This is required by block validation.

    // If somehow we got here and both flags are false, return immediately. This should not happen if called
    // from StakeMiner, because one or both of the flags must be set to trigger the call, but check anyway.
    if (!fEnableStakeSplit && !fEnableSideStaking)
        return;

    // Record the script public key for the base coinstake so we can reuse.
    CScript CoinStakeScriptPubKey = mtxCoinstake.vout[1].scriptPubKey;

    // The maximum number of outputs allowed on the coinstake txn is 3 for block version 9 and below and
    // 8 for 10 and above (excluding MRC outputs). The first one must be empty, so that gives 2 and 7 usable ones,
    // respectively. MRC outputs are excluded here. They are addressed in CreateMRC separately. Unlike in other areas,
    // the foundation sidestake IS COUNTED in the GetMRCOutputLimit because it is a sidestake, but handled in the
    // CreateMRCRewards function and not here. For block version 12+ nMaxOutputs is 10, which gives 9 usable.
    unsigned int nMaxOutputs = GetCoinstakeOutputLimit(blocknew.nVersion) - GetMRCOutputLimit(blocknew.nVersion, true);

    // Set the maximum number of sidestake outputs to two less than the maximum allowable coinstake outputs
    // to ensure outputs are reserved for the coinstake output itself and the empty one. Any sidestake
    // addresses and percentages in excess of this number will be ignored.
    unsigned int nMaxSideStakeOutputs = nMaxOutputs - 2;

    // Initialize nOutputUsed at 1, because one is already used for the empty coinstake flag output.
    unsigned int nOutputsUsed = 1;

    // Mandatory and local sidestake computation — only needed when sidestaking is active.
    std::vector<GRC::BlockRewardRules::MandatorySidestakeSpec> mandatory_specs;
    SideStakeAlloc local_sidestakes;
    // The remainder rule ("send the rest") is pulled out of local_sidestakes before the
    // shuffle: its destination is deterministic, it reserves an output for itself (so the
    // explicit rules see one fewer slot), and it is allocated last.
    SideStakeAlloc remainder_rule;
    // Whether the remainder can emit at all: screened where the output slot is
    // reserved below, consumed where the output is emitted. Declared at function
    // scope because the reservation lives inside a narrower block than the emission.
    bool remainder_emits = false;
    unsigned int nExplicitOutputLimit = nMaxSideStakeOutputs;
    unsigned int nMandatoryOutputLimit = GetMandatorySideStakeOutputLimit(blocknew.nVersion);

    // The coinstake destination. Needed both for the mandatory sidestake spec below and by the
    // voluntary allocation lambda, which suppresses a sidestake back to the staking address.
    CTxDestination coinstake_dest;
    bool have_coinstake_dest = ExtractDestination(CoinStakeScriptPubKey, coinstake_dest);

    if (fEnableSideStaking) {
        // Compute the mandatory sidestake spec using BlockRewardRules — the shared invariant computation that
        // both miner and validator consume. This replaces the separate ActiveSideStakeEntries() call and manual
        // dust/address filtering that previously lived only here, eliminating the class of drift bugs where the
        // miner and validator made different eligibility decisions (see #2848).
        if (!have_coinstake_dest) {
            LogPrintf("WARN: SplitCoinStakeOutput: could not extract coinstake destination, "
                      "skipping mandatory sidestake spec computation.");
        }

        if (have_coinstake_dest) {
            GRC::BlockRewardRules rules(pindexBest, blocknew.nVersion, blocknew.nTime);

            mandatory_specs = GRC::BlockRewardRules::FilterEligible(
                rules.ComputeEligibleMandatorySidestakes(coinstake_dest, nReward));
        }

        // Shuffle when over the limit — non-deterministic selection. The validator cannot reproduce the shuffle
        // and doesn't need to; it matches against the eligible set regardless of order.
        if (mandatory_specs.size() > nMandatoryOutputLimit) {
            Shuffle(mandatory_specs.begin(), mandatory_specs.end(), FastRandomContext());
        }

        // If the number of voluntary sidestaking allocation entries exceeds the remaining output capacity, then
        // shuffle the list to support sidestaking with more than the available number of entries. This is a super
        // simple solution but has some disadvantages. If the person made a mistake and has the entries in the config
        // file add up to more than 100%, then those entries resulting in a cumulative total over 100% will always be
        // excluded, not just randomly excluded, because the cumulative check is done in the order of the entries in
        // the config file. This is not regarded as a big issue, because all of the entries are supposed to add up to
        // less than or equal to 100%. Also when there are more than the available number of entries, the residual
        // returned to the coinstake will vary when the entries are shuffled, because the total percentage of the
        // selected entries will be randomized. No attempt to renormalize the percentages is done.
        local_sidestakes
            = GRC::GetSideStakeRegistry().ActiveSideStakeEntries(GRC::SideStake::FilterFlag::LOCAL, false);

        // Date window gate: rules whose window does not contain the candidate block time
        // are dropped here, before the shuffle and before SumAllocation and slot
        // accounting, following the existing per-entry skip pattern. Their shares stay
        // with the coinstake output — or flow to the remainder rule when one is present,
        // because the remainder takes whatever the applied rules leave of the reward.
        const int64_t block_time = blocknew.nTime;

        local_sidestakes.erase(
            std::remove_if(local_sidestakes.begin(), local_sidestakes.end(),
                           [block_time](const GRC::SideStake_ptr& rule) { return !rule->ActiveAt(block_time); }),
            local_sidestakes.end());

        // Pull the remainder rule (at most one; the registry enforces it, the first wins
        // if a hand-corrupted settings file smuggled in two) out of the explicit set so
        // it is exempt from the slots-exceeded shuffle and allocated last.
        for (auto iterRule = local_sidestakes.begin(); iterRule != local_sidestakes.end();) {
            if ((*iterRule)->GetIsRemainder()) {
                if (remainder_rule.empty()) {
                    remainder_rule.push_back(*iterRule);
                }
                iterRule = local_sidestakes.erase(iterRule);
            } else {
                ++iterRule;
            }
        }

        // The remainder reserves one output for itself; the explicit rules share
        // the rest — but only when it can emit. An invalid destination or a rule
        // paying the staking address itself produces no output, and reserving a
        // slot for nothing would push one explicit rule into the shuffle exclusion
        // for no reason. The sub-dust case depends on what the explicit rules pay
        // and cannot be screened here; it keeps the reservation.
        if (!remainder_rule.empty()) {
            const CTxDestination dest = remainder_rule.front()->GetDestination();

            if (!IsValidDestination(dest)) {
                LogPrintf("WARN: SplitCoinStakeOutput: ignoring remainder sidestake invalid address %s.",
                          EncodeDestination(dest));
            } else if (have_coinstake_dest && dest == coinstake_dest) {
                LogPrint(BCLog::LogFlags::MINER,
                         "SplitCoinStakeOutput: remainder rule pays the staking address; share stays home.");
            } else {
                remainder_emits = true;
            }
        }

        nExplicitOutputLimit = nMaxSideStakeOutputs - (remainder_emits ? 1u : 0u);

        if (local_sidestakes.size() > nExplicitOutputLimit
                                          - std::min<unsigned int>(nMandatoryOutputLimit,
                                                                   mandatory_specs.size())) {
            Shuffle(local_sidestakes.begin(), local_sidestakes.end(), FastRandomContext());
        }
    }

    // Initialize remaining stake output value to the total value of output for stake, which also includes
    // (interest or CBR), research rewards, and fees to the miner from the transactions in the block. vout elements at
    // index entries higher than 1 are MRC outputs.
    int64_t nRemainingStakeOutputValue = mtxCoinstake.vout[1].nValue;

    // We need the input value later.
    int64_t nInputValue = nRemainingStakeOutputValue - nReward;

    // Save the original coinstake vout and then clear the coinstake vout to prepare for splitting. The saved coinstake vout
    // also contains MRC outputs if MRC requests were bound in the block and validated by CreateMRC. Note that the additional
    // reward to the staker due from the allocated fees from MRC have already been added to the coinstake output. This was
    // the critical step to ensure the splitting is done correctly.
    std::vector<CTxOut> orig_coinstake_vout = mtxCoinstake.vout;

    mtxCoinstake.vout.clear();

    CScript SideStakeScriptPubKey;
    GRC::Allocation SumAllocation;

    // Value of the local shares that stay home because the rule pays the staking
    // address itself (their own outputs, suppressed above). It never leaves
    // nRemainingStakeOutputValue, but the exact-100% formula and the remainder base
    // must net it out or they would double-count it.
    int64_t nHomeBoundValue = 0;

    // Lambda for voluntary sidestake allocation. This iterates through the provided sidestake vector until either all
    // elements are processed, the maximum number of sidestake outputs is reached via the provided output_limit, or
    // accumulated allocation will exceed 100%. Mandatory sidestakes are allocated separately above via the shared spec.
    const auto allocate_sidestakes = [&](SideStakeAlloc sidestakes, unsigned int output_limit) {
        for (auto iterSideStake = sidestakes.begin();
             (iterSideStake != sidestakes.end())
             && (nOutputsUsed <= output_limit);
             ++iterSideStake)
        {
            CTxDestination address = iterSideStake->get()->GetDestination();
            GRC::Allocation allocation = iterSideStake->get()->GetAllocation();

            if (!IsValidDestination(address))
            {
                LogPrintf("WARN: SplitCoinStakeOutput: ignoring sidestake invalid address %s.",
                          EncodeDestination(address));
                continue;
            }

            // It is entirely possible that the coinstake could be from an address that is specified in one of the sidestake
            // entries if the sidestake address(es) are local to the staking wallet. There is no reason to sidestake in that
            // case. The coins should flow down to the coinstake outputs and be returned there. This will also simplify the
            // display logic in the UI, because it makes the sidestake and coinstake outputs disjoint from an address point
            // of view.
            //
            // The comparison MUST be on the destination, not the script. SideStakeScriptPubKey is P2PKH while
            // CreateCoinStake converts a TX_PUBKEYHASH kernel to P2PK, so a script comparison never matched and this
            // suppression silently did nothing: a voluntary sidestake back to the staking address was emitted anyway,
            // leaving the coinstake and sidestake outputs sharing an address after all. Mandatory sidestakes already
            // compare destinations (BlockRewardRules::ComputeEligibleMandatorySidestakes).
            //
            // Such a rule stays home, but it COUNTS as allocated: with a remainder rule present, an uncounted
            // own-address share would leak to the remainder destination, and a later final rule judged against
            // the 100% mark would pay it twice. The share is netted out of the exact-100% formula and of the
            // remainder base through nHomeBoundValue below; it never leaves the home output itself.
            if (have_coinstake_dest && address == coinstake_dest) {
                if (SumAllocation + allocation > 1) {
                    LogPrintf("WARN: SplitCoinStakeOutput: allocation percentage over 100 percent, "
                              "ending sidestake allocations.");
                    break;
                }

                if (SumAllocation + allocation < 1) {
                    nHomeBoundValue += (allocation * nReward).ToCAmount();
                } else if (SumAllocation + allocation == 1) {
                    nHomeBoundValue += nRemainingStakeOutputValue - nInputValue - nHomeBoundValue;
                }

                SumAllocation += allocation;
                continue;
            }

            // Do not process a distribution that would result in an output less than 1 CENT. This will flow back into
            // the coinstake below. Prevents dust build-up. For mandatory sidestakes, dust elimination is handled by
            // the shared spec (ComputeEligibleMandatorySidestakes) above — this check applies to voluntary sidestakes
            // only.
            //
            // Note that nOutputsUsed is NOT incremented if the output is suppressed by this check.
            if (allocation * nReward < CENT)
            {
                LogPrintf("WARN: SplitCoinStakeOutput: distribution %f too small to address %s.",
                          CoinToDouble((allocation * nReward).ToCAmount()),
                          EncodeDestination(address)
                          );
                continue;
            }

            if (SumAllocation + allocation > 1)
            {
                LogPrintf("WARN: SplitCoinStakeOutput: allocation percentage over 100 percent, "
                          "ending sidestake allocations.");
                break;
            }

            // Push to an output the (reward times the allocation) to the address, increment the accumulator for allocation,
            // decrement the remaining stake output value, and increment outputs used.

            SideStakeScriptPubKey.SetDestination(address);

            int64_t nSideStake = 0;

            // For allocations ending less than 100% assign using sidestake allocation.
            if (SumAllocation + allocation < 1)
                nSideStake = (allocation * nReward).ToCAmount();
            // We need to handle the final sidestake differently in the case it brings the total allocation up to 100%,
            // because testing showed in corner cases the output return to the staking address could be off by one Halford.
            else if (SumAllocation + allocation == 1)
                // Simply assign the special case final nSideStake the remaining output value minus input value to ensure
                // a match on the output flowing down. The home-bound own-address shares are part of that remainder, so
                // they are netted out; without them nHomeBoundValue is 0 and this is the old formula untouched.
                nSideStake = nRemainingStakeOutputValue - nInputValue - nHomeBoundValue;

            mtxCoinstake.vout.push_back(CTxOut(nSideStake, SideStakeScriptPubKey));

            LogPrintf("SplitCoinStakeOutput: create sidestake UTXO %i value %f to address %s",
                      nOutputsUsed,
                      CoinToDouble((allocation * nReward).ToCAmount()),
                      EncodeDestination(address)
                      );
            SumAllocation += allocation;
            nRemainingStakeOutputValue -= nSideStake;
            nOutputsUsed++;
        }
    };

    if (fEnableSideStaking) {
        // Allocate mandatory sidestakes from the shared spec. The spec entries have pre-computed required_amount
        // values from the same computation the validator uses, so miner and validator are guaranteed to agree on
        // eligibility and amounts. The 100% allocation cap and output limit are still enforced here to integrate
        // with the voluntary sidestake flow that follows.
        {
            unsigned int mandatory_count = 0;

            for (const auto& spec : mandatory_specs) {
                if (mandatory_count >= nMandatoryOutputLimit) break;

                if (SumAllocation + spec.alloc > 1) {
                    LogPrintf("WARN: SplitCoinStakeOutput: mandatory allocation percentage over 100 percent, "
                              "ending mandatory sidestake allocations.");
                    break;
                }

                CScript script;
                script.SetDestination(spec.dest);

                int64_t nSideStake = 0;

                // For allocations ending less than 100% assign using the spec's pre-computed amount.
                if (SumAllocation + spec.alloc < 1) {
                    nSideStake = spec.required_amount;
                }
                // Handle the final sidestake differently when it brings total allocation to exactly 100%,
                // because testing showed in corner cases the output return to the staking address could be
                // off by one Halford.
                else if (SumAllocation + spec.alloc == 1) {
                    nSideStake = nRemainingStakeOutputValue - nInputValue;
                }

                mtxCoinstake.vout.push_back(CTxOut(nSideStake, script));

                LogPrintf("SplitCoinStakeOutput: create mandatory sidestake UTXO %i value %f to address %s",
                          nOutputsUsed,
                          CoinToDouble(nSideStake),
                          EncodeDestination(spec.dest));

                SumAllocation += spec.alloc;
                nRemainingStakeOutputValue -= nSideStake;
                nOutputsUsed++;
                ++mandatory_count;
            }
        }

        // Iterate through local SideStake vector until either all elements processed, the maximum number of
        // sidestake outputs is reached, or accumulated allocation will exceed 100%.
        allocate_sidestakes(local_sidestakes, nExplicitOutputLimit);

        // Remainder ("send the rest"): allocate whatever survives the mandatory
        // contracts and the explicit rules. The arithmetic is the existing
        // final-rule-to-exact-100% one: the leftover of the reward is exactly
        // nRemainingStakeOutputValue - nInputValue, so skipped shares (dust, invalid,
        // out of window) land here too — the dialog says so when the box is ticked.
        // The invalid and own-address cases were screened where the output slot was
        // reserved; here only the value itself can still keep the rule from emitting.
        if (remainder_emits && nOutputsUsed <= nMaxSideStakeOutputs) {
            const CTxDestination remainder_dest = remainder_rule.front()->GetDestination();

            // Whatever the applied rules leave of the reward, net of the shares that stay home because a rule
            // pays the staking address itself.
            const int64_t nRemainderValue = nRemainingStakeOutputValue - nInputValue - nHomeBoundValue;

            // Zero or dust: skip; the share stays home, same shape as the explicit
            // dust pattern. Prevents zero-value outputs.
            if (nRemainderValue < CENT) {
                LogPrint(BCLog::LogFlags::MINER,
                         "SplitCoinStakeOutput: remainder %f too small to address %s; stays home.",
                         CoinToDouble(nRemainderValue),
                         EncodeDestination(remainder_dest));
            } else {
                CScript RemainderScriptPubKey;
                RemainderScriptPubKey.SetDestination(remainder_dest);

                mtxCoinstake.vout.push_back(CTxOut(nRemainderValue, RemainderScriptPubKey));

                LogPrintf("SplitCoinStakeOutput: create remainder sidestake UTXO %i value %f to address %s",
                          nOutputsUsed,
                          CoinToDouble(nRemainderValue),
                          EncodeDestination(remainder_dest));

                nRemainingStakeOutputValue -= nRemainderValue;
                nOutputsUsed++;
            }
        }
    }

    // By this point, if SideStaking was used and 100% was allocated nRemainingStakeOutputValue will be
    // the original base coinstake. The other extreme is no sidestaking, in which case nRemainingStakeOutputValue is the
    // base coinstake + all of the reward. In any case, we will now compute the number of split stake outputs needed,
    // limiting actual number of split stake outputs to remaining available (nMaxOutputs - nOutputsUsed). There will be
    // at least one available, because if sidestaking is activated, it is limited to nMaxOutputs - 2.
    // Don't do any work here except pushing a single output if flag is false.
    if (fEnableStakeSplit)
    {
        unsigned int nSplitStakeOutputs = min((nMaxOutputs - nOutputsUsed),
                                              GetNumberOfStakeOutputs(nRemainingStakeOutputValue,
                                                                      nMinStakeSplitValue,
                                                                      dEfficiency));
        LogPrint(BCLog::LogFlags::MINER, "SplitCoinStakeOutput: nStakeOutputs = %u", nSplitStakeOutputs);

        // Set Actual Stake output value for split stakes to remaining output value divided by the number of split
        // stake outputs.
        int64_t nActualStakeOutputValue = nRemainingStakeOutputValue / nSplitStakeOutputs;

        LogPrint(BCLog::LogFlags::MINER, "SplitCoinStakeOutput: nSplitStakeOutputs = %f", nSplitStakeOutputs);
        LogPrint(BCLog::LogFlags::MINER, "SplitCoinStakeOutput: nActualStakeOutputValue = %f",
                 CoinToDouble(nActualStakeOutputValue));

        int64_t nSumStakeOutputValue = 0;
        for (unsigned int i = 1; i < nSplitStakeOutputs; i++)
        {
            mtxCoinstake.vout.push_back(CTxOut(nActualStakeOutputValue, CoinStakeScriptPubKey));
            LogPrintf("SplitCoinStakeOutput: create stake UTXO %i value %f", nOutputsUsed,
                      CoinToDouble(nActualStakeOutputValue));
            nOutputsUsed++;
            nSumStakeOutputValue += nActualStakeOutputValue;
        }
        // For the last UTXO, subtract the running sum from the desired total, which does not include the last UTXO
        // so far, to recover anything lost from rounding. This will be a very small difference from the others.
        // The reason we go through this trouble is that integer division rounds down, and we don't even want
        // to have the wallet lose 1 Halford.
        mtxCoinstake.vout.push_back(CTxOut((nRemainingStakeOutputValue - nSumStakeOutputValue), CoinStakeScriptPubKey));
        LogPrintf("SplitCoinStakeOutput: create stake UTXO %i value %f", nOutputsUsed,
                  CoinToDouble(nRemainingStakeOutputValue - nSumStakeOutputValue));
    }
    else
    {
        // Stake splitting flag is false, so just push back a single output with the remaining output value.
        mtxCoinstake.vout.push_back(CTxOut(nRemainingStakeOutputValue, CoinStakeScriptPubKey));
    }

    // Now, the outputs are in the wrong order. We had to do the rewards distribution first
    // because it can be of variable number of elements, and if someone puts an address on the list,
    // there is a reasonable expectation it should succeed, while the stake splitting is a luxury.
    // One of the coinstake outputs MUST be at vout[1] to pass block validation, so we will
    // add the empty one at the end. And then use std::reverse to reverse vout.begin() to vout.end().
    // This will put the correct vout[0] and vout[1] in the right place.
    mtxCoinstake.vout.push_back(CTxOut(0, CScript()));
    std::reverse(mtxCoinstake.vout.begin(), mtxCoinstake.vout.end());

    // Add the MRC outputs back now that the splitting/sidestaking is done. We start at 2, because the empty output and the
    // original unsplit coinstake have already been handled above.
    for (unsigned int i = 2; i < orig_coinstake_vout.size(); ++i) {
        mtxCoinstake.vout.push_back(orig_coinstake_vout[i]);
    }

    // The final state here of the coinstake blocknew.vtx[1].vout is
    // [empty],
    // [reward split 1], [reward split 2], ... , [reward split m],
    // [mandatory sidestake 1], ... , [mandatory sidestake n]
    // [sidestake 1], ... , [sidestake p],
    // [MRC 1], ..., [MRC q].
    //
    // Currently according to the output limit rules encoded in CreateMRC and here:
    // For block version 10-11:
    // one empty, m <= 7, n = 0, n + p <= 6, m + n + p <= 7 (i.e. empty + m + n + p <= 8), and q = 0, total <= 8..
    //
    // For block version 12:
    // one empty, m <= 9, n = 0, n + p <= 8, m + n + p <= 9 (i.e. empty + m + n + p <= 10), and q <= 10, total <= 20.
    // (On testnet q <= 3, total <= 13.)

    // For block version 13+:
    // one empty, m <= 9, n <= 4, n + p <= 8, m + n + p <= 9 (i.e. empty + m + n + p <= 10), and q <= 10, total <= 20.
    // (On testnet q <= 3, total <= 13.)

    // The total generated GRC is the total of the reward splits - the fees (the original GridcoinReward which is the
    // research reward + CBR), plus the total of the MRC outputs 2 to p (these outputs already have the fees subtracted)
    // MRC output 1 is always to the foundation (it is essentially a sidestake) and represents a cut of the MRC fees.
}

unsigned int GetNumberOfStakeOutputs(int64_t &nValue, int64_t &nMinStakeSplitValue, double &dEfficiency) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    int64_t nDesiredStakeOutputValue = 0;
    unsigned int nStakeOutputs = 1;

    // For the definition of the constant G, please see
    // https://docs.google.com/document/d/1OyuTwdJx1Ax2YZ42WYkGn_UieN0uY13BTlA5G5IAN00/edit?usp=sharing
    // Refer to page 5 for G. This link is a draft of an upcoming bluepaper section.
    const double G = 9942.2056;

    // If the stake output provided to GetNumberofStakeOutputs is not greater than nMinStakeSplitValue then there will
    // be only one output, so skip calculations and return(nStakeOutputs) which is initialized to 1.
    if (nValue > nMinStakeSplitValue)
    {
        // Set Desired UTXO size post stake based on passed in efficiency and difficulty, but do not allow to go below
        // passed in MinStakeSplitValue. Note that we use GetAverageDifficulty over a 4 hour (160 block period) rather than
        // StakeKernelDiff, because the block to block difficulty has too much scatter. Please refer to the above link,
        // equation (27) on page 10 as a reference for the below formula.
        nDesiredStakeOutputValue = G * GRC::GetAverageDifficulty(160) * (3.0 / 2.0) * (1 / dEfficiency  - 1) * COIN;
        nDesiredStakeOutputValue = max(nMinStakeSplitValue, nDesiredStakeOutputValue);

        LogPrint(BCLog::LogFlags::MINER, "GetNumberOfStakeOutputs: nDesiredStakeOutputValue = %f",
                 CoinToDouble(nDesiredStakeOutputValue));

        // Divide nValue by nDesiredStakeUTXOValue. We purposely want this to be integer division to round down.
        nStakeOutputs = max((int64_t) 1, nValue / nDesiredStakeOutputValue);

        LogPrint(BCLog::LogFlags::MINER, "GetNumberOfStakeOutputs: nStakeOutputs = %u", nStakeOutputs);
    }

    return nStakeOutputs;
}

bool SignStakeBlock(CBlock &block, CKey &key,
                    vector<const CWalletTx*> &StakeInputs, CWallet *pwallet) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    //Sign the coinstake transaction. Post-F3 CTransaction fields are const, so
    //sign on a local CMutableTransaction and copy back when complete.
    CMutableTransaction mtxCoinstake(block.vtx[1]);

    // Through the staking accessor, so that a wallet unlocked for staking only
    // signs its coinstake.
    const StakingSigningProvider provider(*pwallet, MinerStakingKeyAccess());

    unsigned nIn = 0;
    for (auto const& pcoin : StakeInputs)
    {
        if (!SignSignature(provider, *pcoin, mtxCoinstake, nIn++))
        {
            return error("SignStakeBlock: failed to sign coinstake");
        }
    }
    block.vtx[1] = CTransaction(std::move(mtxCoinstake));

    // Researcher claim signatures depend on the coinstake transaction, so we
    // sign claims after we sign the coinstake. The claim lives inside
    // vtx[0].vContracts[0] (for v2+ blocks). CTransaction fields are const
    // and the transaction hash is cached at construction time, so mutating
    // the claim in place via const_cast (as the pre-F3 code did) leaves
    // vtx[0].GetHash() stale and produces a merkle root on the wire that
    // does not match the serialized content. Instead, pull a copy of the
    // claim, sign the copy, and rebuild vtx[0] with the signed claim so
    // the cached hash reflects the final on-wire content.
    assert(!block.vtx[0].vContracts.empty());
    GRC::Claim signed_claim = block.PullClaim();
    if (!TrySignClaim(pwallet, signed_claim, block)) {
        return error("%s: failed to sign claim", __func__);
    }

    CMutableTransaction mtxCoinbase(block.vtx[0]);
    const uint32_t contract_version = mtxCoinbase.vContracts[0].m_version;
    mtxCoinbase.vContracts[0] = GRC::MakeContract<GRC::Claim>(
        contract_version,
        GRC::ContractAction::ADD,
        std::move(signed_claim));
    block.vtx[0] = CTransaction(std::move(mtxCoinbase));

    // The lazy claim cache on CBlock is stale after the rebuild above —
    // GetClaim() on the post-assignment block would still be correct for
    // v2+ blocks (it reads vContracts[0] directly), but resetting it is
    // the defensive move in case legacy v1 paths ever populate it.
    block.m_claim_contract_cache = GRC::Contract();

    //Sign the whole block
    block.hashMerkleRoot = BlockMerkleRoot(block);
    if( !key.Sign(block.GetHash(), block.vchBlockSig) )
    {
        return error("SignStakeBlock: failed to sign block");
    }

    return true;
}

//! Explicit superblock staged by the regtest-only generatesuperblock RPC.
//! Carried by the next block built, and consumed exactly once, by AttachSuperblock.
static std::optional<GRC::Superblock> g_regtest_staged_superblock GUARDED_BY(cs_main);

void StageRegtestSuperblock(GRC::Superblock superblock) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    assert(Params().IsMockableChain()); // LINT-OK-ASSERT: regtest-only entry guard, unreachable via the RPC gate; abort beats staging a synthetic superblock on a live chain
    g_regtest_staged_superblock = std::move(superblock);
}

//!
//! \brief Decide whether the block being built carries a superblock, and build it.
//!
//! The miner decides this once the block's time is set and before it chooses the block's transactions: a block that
//! carries a superblock pays no MRC. AttachSuperblock() puts the superblock returned here into the block's claim.
//!
//! \param nBlockTime The time of the block being built.
//!
//! \return The superblock the block carries, or none.
//!
std::optional<GRC::Superblock> SuperblockForNewBlock(int64_t nBlockTime) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    GRC::Superblock superblock;

    if (Params().IsMockableChain()) {
        // Under -regtest, the only path to a superblock is the explicit
        // `generatesuperblock` RPC. Scrapers are disabled, so auto-attach has
        // nothing to attach: take a staged superblock if the RPC left one,
        // and otherwise stay silent exactly as before, so blocks produced by
        // the deterministic staker carry no synthetic quorum payloads. The
        // staged superblock is consumed when it is attached.
        if (!g_regtest_staged_superblock) {
            return std::nullopt;
        }

        superblock = *g_regtest_staged_superblock;
    } else {
        if (ScraperOutOfSync(nBestHeight + 1)) {
            LogPrintf("%s: Out of sync.", __func__);
            return std::nullopt;
        }

        if (!GRC::Quorum::SuperblockNeeded(nBlockTime)) {
            LogPrintf("%s: Not needed.", __func__);
            return std::nullopt;
        }

        superblock = GRC::Quorum::CreateSuperblock();
    }

    if (!superblock.WellFormed()) {
        LogPrintf("%s: Local contract empty.", __func__);

        // A staged superblock that is not well formed is consumed here, as no block will carry it.
        if (Params().IsMockableChain()) {
            g_regtest_staged_superblock.reset();
        }

        return std::nullopt;
    }

    return superblock;
}

//!
//! \brief Put the superblock that SuperblockForNewBlock() returned into the claim of the block being built.
//!
//! \param mtxCoinbase The block's coinbase, which holds the claim.
//! \param superblock  The superblock.
//! \param nBlockTime  The time of the block being built.
//!
void AttachSuperblock(CMutableTransaction& mtxCoinbase, GRC::Superblock superblock, int64_t nBlockTime)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // The staged regtest superblock is consumed exactly once, here.
    if (Params().IsMockableChain()) {
        g_regtest_staged_superblock.reset();
    }

    // Re-stamp the greylist record anchored at the block being created (no-op below the
    // redesign gate). The cached contract can have been built at an earlier tip; the record
    // must carry the ONE anchor a validator can recover -- the containing block. Verified
    // safe here: StakeBlock.nTime is final before this call, and the quorum hash excludes
    // m_project_status, so re-stamping cannot change the contract hash other nodes match.
    GRC::GetAutoGreylistCache()->StampProjectStatus(superblock, pindexBest->nHeight + 1,
                                                    nBlockTime, pindexBest);

    GRC::Claim claim = mtxCoinbase.vContracts[0].CopyPayloadAs<GRC::Claim>();

    claim.m_quorum_hash = superblock.GetHash();
    claim.m_superblock.Replace(std::move(superblock));

    LogPrintf(
        "%s: Added our Superblock (size %" PRIszu ").",
        __func__,
        GetSerializeSize(claim.m_superblock, SER_NETWORK, 1));

    mtxCoinbase.vContracts[0] = GRC::MakeContract<GRC::Claim>(
        mtxCoinbase.vContracts[0].m_version,
        GRC::ContractAction::ADD,
        std::move(claim));
}

bool CreateGridcoinReward(
        CMutableTransaction& mtxCoinbase,
        CMutableTransaction& mtxCoinstake,
        CBlock &blocknew,
        CBlockIndex* pindexPrev,
        int64_t &nReward,
        GRC::Claim& claim) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Remove fees from coinbase:
    int64_t nFees = mtxCoinbase.vout[0].nValue;
    mtxCoinbase.vout[0].SetEmpty();

    const GRC::ResearcherPtr researcher = GRC::Researcher::Get();

    // This is transition code for the V11 to V12 block format change, which also corresponds to a version change
    // for the claim contract from 3 to 4.
    if (!IsV12Enabled(pindexPrev->nHeight + 1)) {
        claim.m_version = 3;
    }

    claim.m_mining_id = researcher->Id();

    // If a researcher's beacon expired, generate the block as a non-cruncher. We
    // cannot sign a research claim without the beacon key, so this avoids the
    // issue that prevents a researcher from staking blocks if the beacon does
    // not exist (it expired or it has yet to be advertised).
    //
    if (researcher->Status() == GRC::ResearcherStatus::NO_BEACON) {
        LogPrintf(
            "CreateGridcoinReward: CPID eligible but no active beacon key "
            "found. Staking as non-cruncher.");

        claim.m_mining_id = GRC::MiningId::ForNoncruncher();
    }

    // First argument is coin age - unused since CBR (block version 10)
    nReward = GRC::GetProofOfStakeReward(0, blocknew.nTime, pindexPrev);
    claim.m_block_subsidy = nReward;
    nReward += nFees;

    if (const GRC::CpidOption cpid = claim.m_mining_id.TryCpid()) {
        // The claim is formed from the tally. Check the CPID's reward blocks in
        // the tally against the chain first (Tally::VerifyRewardBlocks()). When
        // the check does not pass, stake as a non-cruncher and ask for the
        // accrual snapshot rebuild. The accrual stays pending for a later stake.
        if (const std::optional<GRC::Tally::RewardBlocks> found =
                GRC::Tally::VerifyRewardBlocks(*cpid, pindexPrev))
        {
            const std::string details = strprintf("cpid=%s %s", cpid->ToString(), found->ToString());

            LogPrintf("INFO: CreateGridcoinReward: accrual check: %s. Staking as non-cruncher while research reward "
                      "claims are paused.", details);

            GRC::Tally::RequestAccrualRebuild(details);
            claim.m_mining_id = GRC::MiningId::ForNoncruncher();
        } else {
            claim.m_research_subsidy = GRC::Tally::GetAccrual(*cpid, blocknew.nTime, pindexPrev);

            // If no pending research subsidy value exists, build a non-cruncher claim.
            // This avoids polluting the block index with non-research reward blocks
            // that contain CPIDs which increases the effort needed to load research
            // age context at start-up:
            //
            if (claim.m_research_subsidy <= 0) {
                LogPrintf(
                    "CreateGridcoinReward: No positive research reward pending at "
                    "time of stake. Staking as non-cruncher.");

                claim.m_mining_id = GRC::MiningId::ForNoncruncher();
            } else {
                nReward += claim.m_research_subsidy;
                claim.m_magnitude = GRC::Quorum::GetMagnitude(*cpid).Floating();
            }
        }
    }

    claim.m_client_version = FormatFullVersion().substr(0, GRC::Claim::MAX_VERSION_SIZE);
    claim.m_organization = gArgs.GetArg("-org", "").substr(0, GRC::Claim::MAX_ORGANIZATION_SIZE);

    mtxCoinstake.vout[1].nValue += nReward;

    return true;
}


bool IsMiningAllowed(CWallet *pwallet)
{
    if (pwallet->IsLocked()) {
        g_miner_status.AddError(GRC::MinerStatus::WALLET_LOCKED);
    }

    if (GetDevbuildCripple()) {
        g_miner_status.AddError(GRC::MinerStatus::TESTNET_ONLY);
    }

    // Connection count via the CConnman node-access API (issue #2558 PR 9a);
    // GetNodeCount takes m_nodes_mutex internally, avoiding the TSan race with the
    // ThreadSocketHandler / connection-accept writers. g_connman is null only
    // before StartNode / after shutdown, where zero peers is the correct gate.
    size_t numNodes = g_connman ? g_connman->GetNodeCount(CConnman::CONNECTIONS_ALL) : 0;
    // On regtest (IsMockableChain) a solo node must be able to stake without peers
    // or a synced tip, so functional tests can drive the background staker
    // deterministically (e.g. the stakelimit height ceiling). Skip the peer-count /
    // IBD OFFLINE gate there only; main/testnet keep the full requirement.
    if (!Params().IsMockableChain()
            && (numNodes < GetMinimumConnectionsRequiredForStaking()
                || (!OnTestnet() && IsInitialBlockDownload()))) {
        g_miner_status.AddError(GRC::MinerStatus::OFFLINE);
    }

    if (!gArgs.GetBoolArg("-staking", true)) {
        g_miner_status.AddError(GRC::MinerStatus::DISABLED_BY_CONFIGURATION);
    }

    return g_miner_status.StakingEnabled();
}

// Returns the efficiency-optimal post-stake UTXO size for the current network difficulty,
// reading -stakingefficiency and -minstakesplitvalue (with their clamps and floors) from the
// config regardless of whether -enablestakesplit is set. The effective minimum stake split
// value (in Halfords) and efficiency are returned in the out-params.
int64_t GetOptimalStakeSplitValue(int64_t& nMinStakeSplitValue, double& dEfficiency) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Pull efficiency for UTXO staking from config, but constrain to the interval [0.75, 0.98]. Use default of 0.90.
    dEfficiency = (double)gArgs.GetArg("-stakingefficiency", 90) / 100;
    if (dEfficiency > 0.98)
        dEfficiency = 0.98;
    else if (dEfficiency < 0.75)
        dEfficiency = 0.75;

    // Pull Minimum Post Stake UTXO Split Value from config or command line parameter.
    // Default to 800 and do not allow it to be specified below 800 GRC.
    nMinStakeSplitValue = max(gArgs.GetArg("-minstakesplitvalue", MIN_STAKE_SPLIT_VALUE_GRC), MIN_STAKE_SPLIT_VALUE_GRC)
                          * COIN;

    // For the definition of the constant G, please see
    // https://docs.google.com/document/d/1OyuTwdJx1Ax2YZ42WYkGn_UieN0uY13BTlA5G5IAN00/edit?usp=sharing
    // Refer to page 5 for G. This link is a draft of an upcoming bluepaper section.
    const double G = 9942.2056;

    // Desired UTXO size post stake based on the efficiency and difficulty, but do not allow to go below
    // the MinStakeSplitValue. Note that we use GetAverageDifficulty over a 4 hour (160 block period) rather than
    // StakeKernelDiff, because the block to block difficulty has too much scatter. Please refer to the above link,
    // equation (27) on page 10 as a reference for the below formula.
    int64_t nDesiredStakeOutputValue = G * GRC::GetAverageDifficulty(160) * (3.0 / 2.0) * (1 / dEfficiency  - 1) * COIN;

    return max(nMinStakeSplitValue, nDesiredStakeOutputValue);
}

// This function parses the config file for the directives for stake splitting. It is used
// in StakeMiner for the miner loop and also called by rpc getstakinginfo.
bool GetStakeSplitStatusAndParams(int64_t& nMinStakeSplitValue, double& dEfficiency, int64_t& nDesiredStakeOutputValue) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Parse StakeSplit and SideStaking flags.
    bool fEnableStakeSplit = gArgs.GetBoolArg("-enablestakesplit");
    LogPrint(BCLog::LogFlags::MINER, "StakeMiner: fEnableStakeSplit = %u", fEnableStakeSplit);

    // If stake output splitting is enabled, determine efficiency and minimum stake split value.
    if (fEnableStakeSplit)
    {
        nDesiredStakeOutputValue = GetOptimalStakeSplitValue(nMinStakeSplitValue, dEfficiency);

        LogPrint(BCLog::LogFlags::MINER, "StakeMiner: dEfficiency = %f", dEfficiency);
        LogPrint(BCLog::LogFlags::MINER, "StakeMiner: nMinStakeSplitValue = %f", CoinToDouble(nMinStakeSplitValue));
    }

    return fEnableStakeSplit;
}



void StakeMiner(CWallet *pwallet)
{
    // Make this thread recognisable as the mining thread
    RenameThread("grc-stake-miner");

    int64_t nMinStakeSplitValue = 0;
    double dEfficiency = 0;
    int64_t nDesiredStakeOutputValue = 0;
    SideStakeAlloc vSideStakeAlloc;

    std::string function = __func__;
    function += ": ";

    while (!ShutdownInProgress())
    {
        // nMinStakeSplitValue and dEfficiency are out parameters.
        // cs_main is required for the GetAverageDifficulty(160) lookup inside;
        // scope it tightly so the MilliSleep below doesn't hold the lock.
        bool fEnableStakeSplit;
        {
            LOCK(cs_main);
            fEnableStakeSplit = GetStakeSplitStatusAndParams(nMinStakeSplitValue, dEfficiency, nDesiredStakeOutputValue);
        }

        // If the vSideStakeAlloc is not empty, then set fEnableSideStaking to true. Note that vSideStakeAlloc will not be empty
        // if non-zero allocation mandatory sidestakes are set OR local sidestaking is turned on by the -enablesidestaking config
        // option.
        bool fEnableSideStaking = (!GRC::GetSideStakeRegistry().ActiveSideStakeEntries(GRC::SideStake::FilterFlag::ALL, false).empty());

        // wait for next round
        if (!MilliSleep(nMinerSleep)) return;

        // Regtest stakelimit (Particl-analog): pause once chain height reaches the
        // limit. Keep looping so the thread can resume as soon as the limit is
        // raised. Only consulted on chains where the RPC is reachable; on
        // mainnet/testnet the global stays at 0 and this branch is no-op.
        // nBestHeight is GUARDED_BY(cs_main); read the snapshot under the lock.
        if (Params().IsMockableChain()) {
            const int limit = g_stakelimit_height.load(std::memory_order_relaxed);
            if (limit > 0) {
                int height_now;
                {
                    LOCK(cs_main);
                    height_now = nBestHeight;
                }
                if (height_now >= limit) {
                    continue;
                }
            }
        }

        g_timer.InitTimer("miner", LogInstance().WillLogCategory(BCLog::LogFlags::MISC));

        //clear miner messages
        g_miner_status.ClearErrors();

        if (!IsMiningAllowed(pwallet))
        {
            g_miner_status.ClearLastSearch();
            SetClockWarningStaking(false);
            continue;
        }

        g_timer.GetTimes(function + "IsMiningAllowed", "miner");

        CBlock StakeBlock;
        std::map<GRC::Cpid, std::pair<uint256, GRC::MRC>> mrc_map;
        std::map<GRC::Cpid, uint256> mrc_tx_map;

        LOCK(cs_main);

        g_timer.GetTimes(function + "lock cs_main", "miner");

        CBlockIndex* pindexPrev = pindexBest;

        // * Create a bare block

        StakeBlock.nVersion = ComputeBlockVersion(pindexPrev->nHeight + 1);

        const int64_t adjusted_now = GetAdjustedTime();
        StakeBlock.nTime = GRC::GetStakeTime(pindexPrev, adjusted_now);

        // From v15 the stamp is lifted to parent - 48 when this node's clock is behind the parent. More than 96 s
        // behind, the lifted stamp is outside this node's own acceptance window and the block would be rejected
        // locally, so skip the attempt until the clock catches up.
        if (IsV15Enabled(pindexPrev->nHeight + 1)
            && CheckBlockTime(StakeBlock.nTime, pindexPrev->GetBlockTime(), adjusted_now, true) != BlockTimeCheck::OK) {
            LogPrint(BCLog::LogFlags::MINER, "%s: clock too far behind the last block to stake on it", __func__);
            SetClockWarningStaking(true);
            continue;
        }

        StakeBlock.nNonce = 0;
        StakeBlock.nBits = GRC::GetNextTargetRequired(pindexPrev);
        StakeBlock.vtx.resize(2);

        CMutableTransaction mtxCoinstake;

        // * Try to create a CoinStake transaction
        CKey BlockKey;
        vector<const CWalletTx*> StakeInputs;

        bool createcoinstake_success = CreateCoinStake(StakeBlock, mtxCoinstake, BlockKey, StakeInputs, *pwallet, pindexPrev);
        SetClockWarningStaking(g_miner_status.StakingActive());

        g_timer.GetTimes(function + "CreateCoinStake", "miner");

        if (!createcoinstake_success) continue;

        StakeBlock.nTime = mtxCoinstake.nTime;

        // * create rest of the block. Note that there is a little catch-22 here, because to be entirely proper, for block
        // sizing, CreateGridcoinReward and the SplitCoinstakeOutput should be done first because more outputs may be
        // created; hoewever, CreateGridcoinReward needs to know the total fees from the rest of the block. In reality the
        // current order of this is fine, because we are using MAX_BLOCK_SIZE_GEN/2 as default, and in any case we clamp
        // to MAX_BLOCK_SIZE - 1000, which covers the little extra space taken by the up to six additional outputs allowed
        // for sidestaking/stakesplitting and 5 for MRC payments.
        //
        // Whether the block carries a superblock is decided first, because a block that carries one pays no MRC.
        std::optional<GRC::Superblock> superblock = SuperblockForNewBlock(StakeBlock.nTime);

        g_timer.GetTimes(function + "SuperblockForNewBlock", "miner");

        CMutableTransaction mtxCoinbase;
        if (!CreateRestOfTheBlock(StakeBlock, mtxCoinbase, mtxCoinstake, pindexPrev, mrc_map, superblock.has_value())) {
            continue;
        }

        LogPrintf("INFO: %s: created rest of the block", __func__);

        // * add Gridcoin reward to coinstake, fill-in nReward
        int64_t nReward = 0;
        GRC::Claim claim;
        if (!CreateGridcoinReward(mtxCoinbase, mtxCoinstake, StakeBlock, pindexPrev, nReward, claim)) continue;

        g_timer.GetTimes(function + "CreateGridcoinReward", "miner");

        LogPrintf("INFO: %s: added Gridcoin reward to coinstake", __func__);

        uint32_t claim_contract_version = IsV13Enabled(pindexPrev->nHeight + 1) ? 3 : 2;

        // * Add MRC outputs to coinstake. This has to be done before the coinstake splitting/sidestaking, because
        // Some of the MRC fees go to the miner as part of the reward, and this affects the SplitCoinStakeOutput calculation.
        // Note that nReward here now includes the mrc fees to the staker.
        if (!CreateMRCRewards(mtxCoinbase, mtxCoinstake, StakeBlock, mrc_map, mrc_tx_map, nReward, claim_contract_version, claim, pwallet)) continue;

        g_timer.GetTimes(function + "CreateMRC", "miner");

        LogPrintf("INFO: %s: added MRC reward outputs to coinstake", __func__);

        if (superblock) {
            AttachSuperblock(mtxCoinbase, std::move(*superblock), StakeBlock.nTime);
        }

        g_timer.GetTimes(function + "AttachSuperblock", "miner");

        // Copy back coinbase AFTER CreateMRCRewards and AttachSuperblock
        StakeBlock.vtx[0] = CTransaction(mtxCoinbase);

        // * If argument is supplied desiring stake output splitting or side staking, then call SplitCoinStakeOutput.
        if (fEnableStakeSplit || fEnableSideStaking)
            SplitCoinStakeOutput(mtxCoinstake, StakeBlock, nReward, fEnableStakeSplit, fEnableSideStaking,
                                 nMinStakeSplitValue, dEfficiency);

        // Copy back coinstake AFTER SplitCoinStakeOutput
        StakeBlock.vtx[1] = CTransaction(mtxCoinstake);

        g_timer.GetTimes(function + "SplitCoinStakeOutput", "miner");

        LogPrintf("INFO: %s: performed stakesplitting/sidestaking", __func__);

        // * sign boinchash, coinstake, wholeblock
        if (!SignStakeBlock(StakeBlock, BlockKey, StakeInputs, pwallet)) continue;

        g_timer.GetTimes(function + "SignStakeBlock", "miner");

        LogPrintf("INFO: %s: signed boinchash, coinstake, wholeblock", __func__);

        g_miner_status.IncrementBlocksCreated();

        if (LogInstance().WillLogCategory(BCLog::LogFlags::VERBOSE)) {
            COutPoint stake_prevout = StakeBlock.vtx[1].vin[0].prevout;
            CTransaction stake_input;
            ReadTxFromDisk(stake_input, stake_prevout);

            LogPrintf("INFO: %s: stake input = %s",
                      __func__,
                      FormatMoney(stake_input.vout[stake_prevout.n].nValue));

            for (unsigned int i = 1; i < StakeBlock.vtx[1].vout.size(); ++i) {
                CTxDestination destination;

                ExtractDestination(StakeBlock.vtx[1].vout[i].scriptPubKey, destination);

                LogPrintf("INFO: %s: stake output[%u] = %s, destination = %s",
                          __func__,
                          i,
                          FormatMoney(StakeBlock.vtx[1].vout[i].nValue),
                          EncodeDestination(destination));
            }
        }

        // * delegate to ProcessBlock
        CValidationState stake_state;
        if (!ProcessBlock(nullptr, &StakeBlock, true, stake_state)) {
            error("%s: Block vehemently rejected", __func__);
            continue;
        }

        LogPrintf("INFO: %s: block processed", __func__);

        g_miner_status.UpdateLastStake(StakeBlock.vtx[1].GetHash());

        g_timer.GetTimes(function + "ProcessBlock", "miner");
    } //end while(!ShutdownInProgress())
}

// Regtest helper: run one iteration of the staking pipeline and emit the
// resulting block, or set `err` to the first stage that failed. Called by
// the `generatetoaddress` / `generatesuperblock` RPCs. The caller is expected
// to retry on transient failure (no stake found, etc). Refuses on non-mockable
// chains so it cannot be invoked from network code paths.
//
// The pipeline mirrors StakeMiner's inner body, including the stake-split and
// sidestake step, so regtest blocks carry the same coinstake output layout.
// Refactoring StakeMiner to call this helper itself is still a follow-up — for
// now the duplication is intentional to keep the mainnet/testnet staking path
// untouched, at the cost of having to keep the two pipelines in step by hand.
bool TryMineRegtestBlock(CWallet* pwallet,
                         CBlock& blocknew_out,
                         std::string& err,
                         int stake_time_slot_offset)
{
    if (!Params().IsMockableChain()) {
        err = "TryMineRegtestBlock: only valid on regtest";
        return false;
    }
    if (!pwallet) {
        err = "no wallet";
        return false;
    }

    CBlock StakeBlock;
    std::map<GRC::Cpid, std::pair<uint256, GRC::MRC>> mrc_map;
    std::map<GRC::Cpid, uint256> mrc_tx_map;

    LOCK(cs_main);

    CBlockIndex* pindexPrev = pindexBest;
    if (!pindexPrev) {
        err = "pindexBest is null";
        return false;
    }

    StakeBlock.nVersion = ComputeBlockVersion(pindexPrev->nHeight + 1);

    // Advance the candidate stake time by one 16-second mask slot per retry
    // attempt. CreateCoinStake masks this to STAKE_TIMESTAMP_MASK granularity
    // and evaluates the kernel at that single timestamp — no time search — so a
    // block mined at a masked slot where no coin's kernel hash falls under
    // target fails, and (because generatetoaddress mines many blocks within one
    // 16-second wall-clock window) a same-slot retry re-rolls nothing. Stepping
    // to the next slot rerolls the kernel. Offset 0 (the first attempt) keeps
    // the original behaviour. From v15 a stamp more than 48 s ahead is not
    // accepted, so the retries stay inside the window.
    const bool v15 = IsV15Enabled(pindexPrev->nHeight + 1);
    const int max_offset = v15
        ? static_cast<int>(GRC::V15_FUTURE_TIME_BOUND / (GRC::STAKE_TIMESTAMP_MASK + 1))
        : stake_time_slot_offset;
    const int64_t adjusted_now = GetAdjustedTime();
    StakeBlock.nTime = GRC::GetStakeTime(pindexPrev, adjusted_now
        + static_cast<int64_t>(std::min(stake_time_slot_offset, max_offset)) * (GRC::STAKE_TIMESTAMP_MASK + 1));

    // As in StakeMiner: a clock more than 96 s behind the parent cannot build a
    // block its own validation accepts.
    if (v15 && CheckBlockTime(StakeBlock.nTime, pindexPrev->GetBlockTime(), adjusted_now, true) != BlockTimeCheck::OK) {
        err = "stake time is outside this node's block acceptance window (clock too far behind the last block)";
        return false;
    }
    StakeBlock.nNonce = 0;
    StakeBlock.nBits = GRC::GetNextTargetRequired(pindexPrev);
    StakeBlock.vtx.resize(2);

    CMutableTransaction mtxCoinstake;
    CKey BlockKey;
    std::vector<const CWalletTx*> StakeInputs;

    if (!CreateCoinStake(StakeBlock, mtxCoinstake, BlockKey, StakeInputs, *pwallet, pindexPrev)) {
        err = "CreateCoinStake: no stake found (need a mature UTXO with sufficient weight)";
        return false;
    }
    StakeBlock.nTime = mtxCoinstake.nTime;

    // As in StakeMiner: whether the block carries a superblock is decided before its transactions are chosen. A
    // staged superblock stays staged until it is attached, so the failure exits before that leave it in place.
    std::optional<GRC::Superblock> superblock = SuperblockForNewBlock(StakeBlock.nTime);

    CMutableTransaction mtxCoinbase;
    if (!CreateRestOfTheBlock(StakeBlock, mtxCoinbase, mtxCoinstake, pindexPrev, mrc_map, superblock.has_value())) {
        err = "CreateRestOfTheBlock failed";
        return false;
    }

    int64_t nReward = 0;
    GRC::Claim claim;
    if (!CreateGridcoinReward(mtxCoinbase, mtxCoinstake, StakeBlock, pindexPrev, nReward, claim)) {
        err = "CreateGridcoinReward failed";
        return false;
    }

    uint32_t claim_contract_version = IsV13Enabled(pindexPrev->nHeight + 1) ? 3 : 2;

    if (!CreateMRCRewards(mtxCoinbase, mtxCoinstake, StakeBlock, mrc_map, mrc_tx_map,
                           nReward, claim_contract_version, claim, pwallet)) {
        err = "CreateMRCRewards failed";
        return false;
    }

    // Snapshot any staged regtest superblock before the attach step consumes
    // it. The two failure exits below (signing, ProcessBlock) return to a
    // caller that retries with a new stake timestamp; without restoring the
    // slot, the retry would mine a plain block and silently drop the staged
    // superblock while the RPC still reported success.
    std::optional<GRC::Superblock> staged_backup = g_regtest_staged_superblock;

    if (superblock) {
        AttachSuperblock(mtxCoinbase, std::move(*superblock), StakeBlock.nTime);
    }

    // Copy back coinbase AFTER CreateMRCRewards and AttachSuperblock
    StakeBlock.vtx[0] = CTransaction(mtxCoinbase);

    // Mirror StakeMiner's split/sidestake step so regtest blocks carry the same coinstake output
    // layout as mainnet and testnet -- stake splits, sidestakes, then the MRC region. Must run
    // after CreateMRCRewards: nReward has the staker's cut of the MRC fees added to it there,
    // and SplitCoinStakeOutput treats vout[i >= 2] as the MRC region to save and re-append.
    //
    // Both inputs are off by default (-enablestakesplit defaults false and the sidestake
    // registry is empty on a clean chain), so this is a no-op unless a test opts in --
    // SplitCoinStakeOutput early-returns in that case anyway.
    int64_t nMinStakeSplitValue = 0;
    double dEfficiency = 0;
    int64_t nDesiredStakeOutputValue = 0;

    bool fEnableStakeSplit = GetStakeSplitStatusAndParams(nMinStakeSplitValue, dEfficiency,
                                                          nDesiredStakeOutputValue);

    bool fEnableSideStaking = !GRC::GetSideStakeRegistry()
                                   .ActiveSideStakeEntries(GRC::SideStake::FilterFlag::ALL, false)
                                   .empty();

    if (fEnableStakeSplit || fEnableSideStaking) {
        SplitCoinStakeOutput(mtxCoinstake, StakeBlock, nReward, fEnableStakeSplit,
                             fEnableSideStaking, nMinStakeSplitValue, dEfficiency);
    }

    // Copy back coinstake AFTER SplitCoinStakeOutput
    StakeBlock.vtx[1] = CTransaction(mtxCoinstake);

    if (!SignStakeBlock(StakeBlock, BlockKey, StakeInputs, pwallet)) {
        g_regtest_staged_superblock = std::move(staged_backup);
        err = "SignStakeBlock failed (check beacon / investor mode)";
        return false;
    }

    CValidationState stake_state;
    if (!ProcessBlock(nullptr, &StakeBlock, true, stake_state)) {
        g_regtest_staged_superblock = std::move(staged_backup);
        err = "ProcessBlock rejected the block: " + stake_state.GetRejectReason();
        return false;
    }

    g_miner_status.IncrementBlocksCreated();
    g_miner_status.UpdateLastStake(StakeBlock.vtx[1].GetHash());
    blocknew_out = StakeBlock;
    return true;
}

void ThreadStakeMiner(void* parg)
{
    RenameThread("grc-stakeminer");
    util::ThreadSetInternalName("grc-stakeminer");

    LogPrint(BCLog::LogFlags::NET, "ThreadStakeMiner started");
    CWallet* pwallet = (CWallet*)parg;
    try
    {
        StakeMiner(pwallet);
    }
    catch (std::exception& e)
    {
        PrintException(&e, "ThreadStakeMiner()");
    }
    catch (...)
    {
        PrintException(nullptr, "ThreadStakeMiner()");
    }
    LogPrintf("ThreadStakeMiner exited");
}
