// Copyright (c) 2014-2022 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "gridcoin/mrc.h"

#include "amount.h"
#include "key.h"
#include "gridcoin/account.h"
#include "gridcoin/claim.h"
#include "gridcoin/tally.h"
#include "gridcoin/beacon.h"
#include "gridcoin/quorum.h"
#include "gridcoin/researcher.h"
#include "interfaces/mrc.h"
#include "primitives/block.h"
#include "util.h"
#include "wallet/wallet.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <map>

using namespace GRC;

namespace {
//!
//! \brief Get the hash of a subset of the data in the mrc object used as
//! input to sign or verify a research reward claim.
//!
//! \param last_block_hash: Hash of the block at the head of the chain.
//! \param mrc: mrc transaction of the block that contains the claim.
//!
//! \return The hash that the MRC's signature covers. For a version 2 MRC it is the hash of every field but the
//! signature, with the last block hash given.
//!
uint256 GetMRCHash(
    const MRC& mrc,
    const uint256& last_block_hash)
{
    const CpidOption cpid = mrc.m_mining_id.TryCpid();

    if (!cpid) {
        return uint256();
    }

    CHashWriter hasher(SER_NETWORK, PROTOCOL_VERSION);

    if (mrc.m_version >= 2) {
        hasher << mrc.m_version
               << mrc.m_mining_id
               << mrc.m_client_version
               << mrc.m_organization
               << mrc.m_research_subsidy
               << mrc.m_fee
               << last_block_hash;
    } else {
        hasher << *cpid << mrc.m_fee << last_block_hash;
    }

    return hasher.GetHash();
}
} // anonymous namespace

// -----------------------------------------------------------------------------
// Class: MRC
// -----------------------------------------------------------------------------

MRC::MRC() : MRC(CURRENT_VERSION)
{
}

uint32_t MRC::VersionForBlock(const int height)
{
    return IsV15Enabled(height) ? 2 : 1;
}

MRC::MRC(uint32_t version)
    : m_version(version)
    , m_research_subsidy(0)
    , m_magnitude(0)
    , m_magnitude_unit(0)
{
}

bool MRC::WellFormed() const
{
    if (m_version <= 0 || m_version > MRC::CURRENT_VERSION) {
        return false;
    }

    if (!m_mining_id.Valid() || m_mining_id.Which() != MiningId::Kind::CPID) {
        return false;
    }

    if (m_client_version.empty()) {
        return false;
    }

    if (m_research_subsidy <= 0 || m_signature.empty()) {
        return false;
    }

    return true;
}

std::optional<int64_t> GRC::MRCPaymentInterval(const GRC::CpidOption& cpid,
                                               int64_t last_reward_time,
                                               int64_t reference_time)
{
    // A researcher with a paid reward measures from it. The test is the
    // pre-helper one verbatim: the reward-time term answers for any nonzero
    // time, the fallback stands for exactly zero.
    if (last_reward_time != 0) {
        return reference_time - last_reward_time;
    }

    // A researcher with no paid reward falls back to the age of the active
    // beacon, exactly as ComputeMRCFee does (the same rule, so display and
    // consensus cannot answer with two different figures).
    if (cpid) {
        const BeaconOption beacon = GetBeaconRegistry().Try(*cpid);

        if (beacon) {
            return beacon->Age(reference_time);
        }
    }

    return std::nullopt;
}

CAmount MRC::ComputeMRCFee() const EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    CAmount fee = 0;

    // This is the amount of time where fees will be 100% if someone tries to slip an MRC through.
    const int64_t& zero_payout_interval = Params().GetConsensus().MRCZeroPaymentInterval;

    // Initial fee fraction at end of zero_payout_interval (beginning of valid MRC interval). This is expressed as
    // separate numerator and denominator for integer math. This is fraction of the reward that will be paid as fees
    // at/past the end of the zero_payout_interval.
    const Fraction& fee_fraction = Params().GetConsensus().InitialMRCFeeFractionPostZeroInterval;

    const CpidOption cpid = m_mining_id.TryCpid();

    if (!cpid) return fee;

    const ResearchAccount& account = Tally::GetAccount(*cpid);
    int64_t last_reward_time = account.LastRewardTime();

    // Get the block index of the head of the chain at the time the MRC was filled out.
    auto block_index_element = mapBlockIndex.find(m_last_block_hash);

    // If the mrc last block hash is not in the block index map, just return zero.
    if (block_index_element == mapBlockIndex.end()) return fee;

    CBlockIndex* prev_block_pindex = block_index_element->second;

    int64_t payment_time = prev_block_pindex->nTime;

    // This is for ComputeMRCFee computations on historical MRC contracts, where actual payments have already occurred,
    // in which case the last_reward_time gotten from the accrual system above will not be the right context. In this
    // case we need to go through the block index starting at prev_block_index backwards and manually search for the
    // last reward. Unfortunately this is very expensive, but it is really only used in the getmrcinfo rpc call.
    if (payment_time <= last_reward_time) {
        Beacon_ptr beacon = GetBeaconRegistry().TryActive(*cpid, payment_time);
        if (!beacon) return fee;

        CBlockIndex* last_payment_index = prev_block_pindex;
        bool found_last_payment = false;

        // Find the last payment, whether normal stake or MRC.
        for (; last_payment_index; last_payment_index = last_payment_index->pprev) {

            // Historical normal stake payment
            if (last_payment_index->m_researcher && last_payment_index->m_researcher->m_cpid == *cpid) {
                found_last_payment = true;
                last_reward_time = last_payment_index->nTime;
                break;
            }

            // Historical MRC payment
            for (const auto& mrc_context : last_payment_index->m_mrc_researchers) {
                if (mrc_context->m_cpid == *cpid) {
                    found_last_payment = true;
                    last_reward_time = last_payment_index->pprev->nTime;
                    break;
                }
            }

            // Last normal or MRC payment found. We need this because we have to break out of two levels
            // for historical MRC payments.
            if (found_last_payment) break;
        }

        // We have gone through the whole chain looking for past payments and none have been found, so
        // the last_reward_time is set to the beacon time for the beacon that predates the mrc time.
        if (!found_last_payment) {
            // If the beacon was renewed and the time stamp of this beacon is greater than
            // the time of the last_payment_index, then walk the beacon chain back to the previous beacon.
            while (beacon->m_timestamp > prev_block_pindex->nTime && beacon->Renewed()) {
                beacon = GetBeaconRegistry().GetBeaconDB().find(beacon->m_previous_hash)->second;
            }

            last_reward_time = beacon->m_timestamp;
        }
    }

    // If there is a last reward recorded in the accrual system, or, in the historical context, the history walk
    // has determined a last payment or beacon root datetime, then the payment interval for the MRC request starts
    // there and goes to the paytime time in context, which is for non-historical MRC's the head of the chain for
    // the MRC in the mempool, and for historical MRC's the time of the prev_block_index. If the last_reward_time is
    // zero, we use the age of the current beacon: the whole rule lives in GRC::MRCPaymentInterval, shared with the
    // display helpers so that the fee rule and the GUI answer with one figure.
    const std::optional<int64_t> payment_interval =
        MRCPaymentInterval(cpid, last_reward_time, payment_time);

    if (!payment_interval) {
        // This should not happen, because we should have an active beacon, but just in case return fee of zero.
        return fee;
    }

    const int64_t mrc_payment_interval = *payment_interval;

    // If the payment interval for the MRC is less than the zero payout interval, then set the fees equal to the entire
    // m_research_subsidy, which means the entire accrual will be forfeited. This should not happen because the sending
    // node will use the same rules to validate and not allow sends within zero_payout_interval; however, this implements
    // a serious penalty for someone trying to abuse MRC with a modified client. If a rogue node operator sends an MRC
    // where the payment interval is smaller than zero_payout_interval, and it makes it through, the entire rewards will
    // be taken as fees. If a rogue operator tries to submit an MRC with different fees than should be included, it will
    // fail validation when the staking node checks the MRC when it goes to bind into the block, and the MRC sender will
    // not get paid and still had to pay the burn fee for the MRC transaction.
    //
    // TODO: Put the payment_time in the MRC object so that fees can be validated in AcceptToMemoryPool and DoS exerted
    // for invalid fees.
    if (mrc_payment_interval < zero_payout_interval) return m_research_subsidy;

    // This is a simple model that is very deterministic and will not cause consensus problems. It is essentially the
    // straight line estimate of the m_research_subsidy at mrc_payment_interval * the fee fraction, which is (pure math)
    // m_research_subsidy * (zero_payout_interval / mrc_payment_interval) * fee_fraction.
    //
    // If the magnitude of the cpid with the MRC is constant, this has the effect of holding fees constant at
    // the value they would have been at the zero_payout_interval and keeping them there as the mrc_payment_interval gets
    // larger. From the point of view of the actual MRC, the payment fees as a percentage of the m_research_subsidty
    // decline as c/t where c is a constant and t is elapsed time.
    //
    // If the MRC is exactly at the end of the zero_payout_interval, the fees are effectively
    // fee_fraction * m_research_subsidy.

    // To accommodate V13+ blocks which can have much larger magnitude units (up to 5), we have changed the fee calculation
    // to switch to 256 bit integer calculations if necessary similar to what is in AccrualDelta(). The rationale for the overflow
    // test is as follows. The m_research_subsidy converted back to GRC (which divides by 100,000,000 and therefore rounds down) + 1
    // to get the equivalent of rounding up, then multiplied by the zero_payout_interval and the fee_fraction numerator is checked
    // against the max numeric limit of CAmount divided by 100,000,000. If it is greater than this, then 256 bit integer arithmetic
    // is used else the original calculation is used.
    CAmount overflow_test = (m_research_subsidy / COIN + 1) * zero_payout_interval * fee_fraction.GetNumerator();

    if (overflow_test > std::numeric_limits<CAmount>::max() / COIN) {
        arith_uint256 fee_bn = m_research_subsidy;
        fee_bn *= zero_payout_interval;
        fee_bn *= fee_fraction.GetNumerator();
        fee_bn /= mrc_payment_interval;
        fee_bn /= fee_fraction.GetDenominator();

        fee = fee_bn.GetLow64();
    } else {
        fee = m_research_subsidy * zero_payout_interval * fee_fraction.GetNumerator()
                                 / mrc_payment_interval / fee_fraction.GetDenominator();
    }

    return fee;
}

bool MRC::Sign(CKey& private_key)
{
    const CpidOption cpid = m_mining_id.TryCpid();

    if (!cpid) {
        return false;
    }

    const uint256 hash = GetMRCHash(*this, m_last_block_hash);

    if (!private_key.Sign(hash, m_signature)) {
        m_signature.clear();
        return false;
    }

    return true;
}

bool MRC::VerifySignature(
    const CPubKey& public_key,
    const uint256& last_block_hash) const
{
    const uint256 hash = GetMRCHash(*this, last_block_hash);

    return public_key.Verify(hash, m_signature);
}

uint256 MRC::GetHash() const
{
    CHashWriter hasher(SER_NETWORK, PROTOCOL_VERSION);

    // MRC contracts do not use the contract action specifier:
    Serialize(hasher, ContractAction::UNKNOWN);

    return hasher.GetHash();
}

// IContractHandler::Validate's contract is loosened here from the base-class
// declaration: cs_main is required (mempool acceptance path holds it; ConnectBlock
// holds it; tests run single-threaded). The base-class declaration in handler.h
// is annotated similarly so the contract is visible polymorphically.
bool GRC::MRCContractHandler::Validate(const Contract& contract, const CTransaction& tx, int& DoS) const EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Fully validate the incoming MRC txn.
    return ValidateMRC(contract, tx, DoS);
}

bool GRC::MRCContractHandler::BlockValidate(const ContractContext& ctx, int& DoS) const EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    return Validate(ctx.m_contract, ctx.m_tx, DoS);
}

bool GRC::MRCTermsHold(CAmount fee_now, CAmount reward_now, CAmount confirmed_fee, CAmount confirmed_net)
{
    return fee_now <= confirmed_fee && reward_now - fee_now >= confirmed_net;
}

bool GRC::MRCLeavesFoundationShare(const MRC& mrc)
{
    const Fraction allocation = FoundationSideStakeAllocation();

    if (!allocation.IsNonZero()) {
        return true;
    }

    return mrc.m_fee * allocation.GetNumerator() / allocation.GetDenominator() > 0;
}

bool GRC::MRCEligibleForClaim(const CpidOption& claim_cpid, const MRC& mrc)
{
    const CpidOption mrc_cpid = mrc.m_mining_id.TryCpid();

    return mrc_cpid && (!claim_cpid || *mrc_cpid != *claim_cpid) && MRCLeavesFoundationShare(mrc);
}

bool GRC::MRCPaidAtNewAddress(std::set<CTxDestination>& paid_addresses, const CTxDestination& address)
{
    return paid_addresses.insert(address).second;
}

std::optional<MRC> GRC::MRCClaimPaidByOutput(const CBlock& block,
                                             const CTransaction& payout_tx,
                                             unsigned int vout,
                                             size_t tail_begin)
{
    if (vout < tail_begin || vout >= payout_tx.vout.size()) {
        return std::nullopt; // outside the block's payout tail
    }

    const CScript& paid_to = payout_tx.vout[vout].scriptPubKey;

    // The output's ordinal among the tail outputs carrying this same script:
    // the k of the deterministic tie-break documented with the declaration.
    size_t ordinal = 0;

    for (size_t i = tail_begin; i < vout; ++i) {
        if (payout_tx.vout[i].scriptPubKey == paid_to) {
            ++ordinal;
        }
    }

    // The block's MRC contracts that derive this payout script, keyed by
    // CPID: a block carries one MRC per CPID by construction, so the map's
    // order is the CPID order the tie-break pairs with. The derivation is
    // the miner's, read from each contract's own record: the CPID's beacon
    // active at the contract's last block. Every contract of the block
    // is collected alongside, for the fallback documented below it.
    std::map<Cpid, MRC> candidates;
    std::map<Cpid, MRC> all_contracts;

    for (const CTransaction& tx : block.vtx) {
        for (const Contract& contract : tx.GetContracts()) {
            if (contract.m_type != ContractType::MRC) {
                continue;
            }

            const MRC mrc = contract.CopyPayloadAs<MRC>();

            const CpidOption cpid = mrc.m_mining_id.TryCpid();

            if (!cpid) {
                continue;
            }

            all_contracts.emplace(*cpid, mrc);

            const auto index_iter = mapBlockIndex.find(mrc.m_last_block_hash);

            if (index_iter == mapBlockIndex.end()) {
                continue; // anchored on no known block: no time to date by
            }

            const BeaconOption mrc_beacon =
                GetBeaconRegistry().TryActive(*cpid, index_iter->second->nTime);

            if (!mrc_beacon) {
                continue; // no current beacon to derive an address from
            }

            CScript script;
            script.SetDestination(mrc_beacon->GetAddress());

            if (script == paid_to) {
                candidates.emplace(*cpid, mrc);
            }
        }
    }

    if (!candidates.empty()) {
        if (ordinal >= candidates.size()) {
            return std::nullopt; // more outputs on this script than claims for it
        }

        return std::next(candidates.begin(), ordinal)->second;
    }

    // Nothing in the block re-derives to this output. That is the shape
    // of the registry, not of the payout: it holds only each CPID's
    // CURRENT beacon, so once a researcher renews to a fresh address,
    // the payouts the old address received can never be re-derived -
    // TryActive hands back the newer beacon, whose script matches
    // nothing here. Which claim a tail output pays has one more source
    // that needs no beacon state to replay: CreateMRCRewards emits the
    // payments iterating a std::map keyed by CPID, so tail output k
    // pays the block's contracts sorted by CPID, the k-th. Take that
    // pairing only when the counts stand one for one - the caller
    // sized this range from the block index context count, which
    // validation fills with one context per paid claim - and stay
    // unresolved rather than guess when a block is odd enough for the
    // two to differ.
    if (all_contracts.size() != payout_tx.vout.size() - tail_begin) {
        return std::nullopt;
    }

    // vout already stands inside the tail, so this ordinal is inside
    // the map the equality above just matched to the tail's length.
    const size_t index = vout - tail_begin;

    return std::next(all_contracts.begin(), index)->second;
}

bool GRC::BlockMayPayMRCs(const bool carries_superblock)
{
    return !carries_superblock;
}

GRC::MRCQueuePosition GRC::MeasureMRCQueue(const std::vector<std::pair<CAmount, Cpid>>& queue, const Cpid& cpid,
                                           CAmount request_fee, int output_limit)
{
    MRCQueuePosition result;

    CAmount tail = std::numeric_limits<CAmount>::max();
    CAmount head = 0;
    bool found = false;

    for (const auto& [mempool_fee, mempool_cpid] : queue) {
        found |= mempool_cpid == cpid;

        if (!found && mempool_fee >= request_fee) ++result.pos;
        head = std::max(head, mempool_fee);
        tail = std::min(tail, mempool_fee);

        ++result.queue_length;
    }

    // Tail converges from CAmount max, but cannot exceed head (e.g. an empty
    // queue leaves tail at max and head at 0).
    tail = std::min(head, tail);

    // The last queue slot that would still be paid: min(queue size,
    // output_limit) - 1, capped at the head fee.
    int pay_limit_fee_pos = std::min<int>(queue.size(), output_limit) - 1;

    CAmount pay_limit = std::numeric_limits<CAmount>::max();
    if (pay_limit_fee_pos >= 0) {
        pay_limit = queue[pay_limit_fee_pos].first;
    }
    pay_limit = std::min(head, pay_limit);

    result.found = found;
    result.head_fee = head;
    result.tail_fee = tail;
    result.pay_limit_fee = pay_limit;

    return result;
}

namespace {
//!
//! \brief Sign the mrc.
//!
//! \param pwallet Supplies beacon private keys for signing.
//! \param pindex   Block index of last block.
//! \param mrc   An initialized mrc to sign.
//! \param mrc_tx The transaction for the mrc.
//!
//! \return \c true if the miner holds active beacon keys used to successfully
//! sign the mrc.
//!
bool TrySignMRC(
    CWallet* pwallet,
    CBlockIndex* pindex,
    GRC::MRC& mrc) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // lock needs to be taken on pwallet here.
    LOCK(pwallet->cs_wallet);

    const GRC::CpidOption cpid = mrc.m_mining_id.TryCpid();

    if (!cpid) {
        return false; // Skip beacon signature for non-crunchers.
    }

    const GRC::BeaconOption beacon = GRC::GetBeaconRegistry().Try(*cpid);

    if (!beacon) {
        return error("%s: No active beacon", __func__);
    }

    // We use pindex->nTime here because the ending interval of the payment is aligned to the last block
    // (the head of the chain), not the MRC transaction time.
    if (beacon->Expired(pindex->nTime)) {
        return error("%s: Beacon expired", __func__);
    }

    CKey beacon_key;

    if (!pwallet->GetKey(beacon->m_public_key.GetID(), beacon_key)) {
        return error("%s: Missing beacon private key", __func__);
    }

    if (!beacon_key.IsValid()) {
        return error("%s: Invalid beacon key", __func__);
    }

    // Note that the last block hash has already been recorded in mrc for binding into the signature.
    if (!mrc.Sign(beacon_key)) {
        return error("%s: Signature failed. Check beacon key", __func__);
    }

    LogPrint(BCLog::LogFlags::MINER,
             "%s: Signed for CPID %s and block hash %s with signature %s",
             __func__,
             cpid->ToString(),
             pindex->GetBlockHash().ToString(),
             HexStr(mrc.m_signature));

    return true;
}
} // anonymous namespace

void GRC::CreateMRC(CBlockIndex* pindex,
                    MRC& mrc,
                    CAmount &nReward,
                    CAmount &fee,
                    CWallet* pwallet, bool no_sign, bool quiet) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const GRC::ResearcherPtr researcher = GRC::Researcher::Get();

    bool err = true;

    switch (researcher->Status())
    {
    case GRC::ResearcherStatus::ACTIVE:
        // Not an error.
        err = false;
        break;
    case GRC::ResearcherStatus::NO_BEACON:
        throw MRC_error(strprintf("%s: CPID eligible but no active beacon key so MRC cannot be formed.", __func__), !quiet);
    case GRC::ResearcherStatus::NONCRUNCHER:
        throw MRC_error(strprintf("%s: MRC request cannot be sent while wallet is in non-cruncher mode.", __func__), !quiet);
    case GRC::ResearcherStatus::NO_PROJECTS:
        // This is handled as no positive research reward pending below.
        err = false;
        break;
    case GRC::ResearcherStatus::POOL:
        throw MRC_error(strprintf("%s: MRC request cannot be sent while wallet is in pool mode.", __func__), !quiet);
    }
    // Invariant: every ResearcherStatus has a case above that either clears err
    // or throws. Guards against a new status added without a case, which would
    // build an MRC for a researcher in an unhandled state.
    if (err) assert(false);

    mrc.m_mining_id = researcher->Id();

    // The MRC is of the version that the block after pindex pays.
    mrc.m_version = MRC::VersionForBlock(pindex->nHeight + 1);

    if (const GRC::CpidOption cpid = mrc.m_mining_id.TryCpid()) {
        // As in the miner: when the check of the CPID's reward blocks does not pass, ask for the accrual snapshot
        // rebuild and form no MRC until it has run. The rebuild's log line carries what the check found.
        if (const std::optional<GRC::Tally::RewardBlocks> found = GRC::Tally::VerifyRewardBlocks(*cpid, pindex)) {
            GRC::Tally::RequestAccrualRebuild(strprintf("cpid=%s %s", cpid->ToString(), found->ToString()));

            throw MRC_error(strprintf("%s: Research reward claims are paused; try again in a few minutes.",
                                      __func__));
        }

        mrc.m_research_subsidy = GRC::Tally::GetAccrual(*cpid, pindex->nTime, pindex);

        // If no pending research subsidy value exists, bail.
        if (mrc.m_research_subsidy <= 0) {
            throw MRC_error(strprintf("%s: No positive research reward pending at time of mrc.", __func__), !quiet);
        } else {
            nReward = mrc.m_research_subsidy;
            mrc.m_magnitude = GRC::Quorum::GetMagnitude(*cpid).Floating();
        }
    }

    mrc.m_client_version = FormatFullVersion().substr(0, GRC::Claim::MAX_VERSION_SIZE);
    mrc.m_organization = gArgs.GetArg("-org", "").substr(0, GRC::Claim::MAX_ORGANIZATION_SIZE);

    mrc.m_last_block_hash = pindex->GetBlockHash();

    CAmount computed_mrc_fee = mrc.ComputeMRCFee();

    // If no input fee provided (i.e. zero), then use computed_mrc_fee and also set parameter to this value. If an input
    // fee is provided, it must be bound by the computed_mrc_fee and the m_research_subsidy (inclusive).
    if (!fee) {
        fee = mrc.m_fee = computed_mrc_fee;
    } else if (fee >= computed_mrc_fee && fee <= mrc.m_research_subsidy) {
        mrc.m_fee = fee;
    } else {
        // Set the output fee equal to computed (for help with error handling)
        CAmount provided_fee = fee;
        fee = computed_mrc_fee;

        if (provided_fee < computed_mrc_fee) {
            throw MRC_error(strprintf("%s: Invalid fee specified for mrc. The specified fee of %s is less than "
                                      "the minimum calculated fee of %s.",
                                      __func__,
                                      FormatMoney(provided_fee),
                                      FormatMoney(computed_mrc_fee)), !quiet);
        } else {
            throw MRC_error(strprintf("%s: Invalid fee specified for mrc. The specified fee of %s is greater than "
                                      "the computed research reward of %s.",
                                      __func__,
                                      FormatMoney(provided_fee),
                                      FormatMoney(mrc.m_research_subsidy)), !quiet);

        }
    }

    if (!no_sign && !TrySignMRC(pwallet, pindex, mrc)) {
        throw MRC_error(strprintf("%s: Failed to sign mrc.", __func__), !quiet);
    }

    LogPrint(BCLog::LogFlags::VERBOSE, "INFO: %s: for %s mrc request created: magnitude %d, "
                                       "research rewards %s, mrc fee %s.",
                __func__,
                mrc.m_mining_id.ToString(),
                mrc.m_magnitude,
                FormatMoney(mrc.m_research_subsidy),
                FormatMoney(mrc.m_fee));
}

int64_t GRC::MRCSecondsUntilPayable(const GRC::CpidOption& cpid,
                                    int64_t last_reward_time,
                                    int64_t reference_time,
                                    int64_t zero_payment_interval)
{
    if (zero_payment_interval <= 0) {
        return -1;
    }

    // The elapsed figure is the one the fee rule uses (beacon age when there
    // is no reward time), so this answers exactly where ComputeMRCFee starts
    // paying a positive amount.
    const std::optional<int64_t> elapsed =
        MRCPaymentInterval(cpid, last_reward_time, reference_time);

    if (!elapsed) {
        return -1;
    }

    // A reference time at or before the last reward: no interval elapsed, the
    // whole wait remains.
    if (*elapsed <= 0) {
        return zero_payment_interval;
    }

    // Past the zero-payout interval the fee is a fraction of the accrual again:
    // a new claim pays now.
    return *elapsed >= zero_payment_interval ? 0 : zero_payment_interval - *elapsed;
}

GRC::MRCSubmitZone GRC::MRCGetSubmitZone(const GRC::CpidOption& cpid,
                                         int64_t last_reward_time,
                                         int64_t reference_time,
                                         int64_t zero_payment_interval)
{
    if (zero_payment_interval <= 0) {
        return MRCSubmitZone::UNKNOWN;
    }

    const std::optional<int64_t> elapsed =
        MRCPaymentInterval(cpid, last_reward_time, reference_time);

    if (!elapsed) {
        return MRCSubmitZone::UNKNOWN;
    }

    // Mempool acceptance rejects a payment interval under half the zero-payout
    // interval, so a claim submitted now would not even propagate. A reference
    // before the last reward (block-time skew) is an interval of 0.
    if (*elapsed < zero_payment_interval / 2) {
        return MRCSubmitZone::REJECTED;
    }

    // Inside the full zero-payout interval ComputeMRCFee takes the entire
    // accrual as the fee: the network accepts the claim and pays the claimant
    // nothing.
    if (*elapsed < zero_payment_interval) {
        return MRCSubmitZone::ZERO_PAYOUT;
    }

    return MRCSubmitZone::PAYABLE;
}
