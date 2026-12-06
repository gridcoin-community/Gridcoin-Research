// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_INTERFACES_MRC_H
#define GRIDCOIN_INTERFACES_MRC_H

#include "interfaces/marshal.h"

#include "amount.h"
#include "uint256.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

class CWallet;

namespace interfaces {

class ConnectionScope;

class Handler;

//! What submitting a claim now would do, consensus-wise: the three zones from
//! the two separate consensus rules (mempool acceptance and the fee formula).
//! Declared here at the seam so the node side and every front end share one
//! enumeration instead of restating the numeric values; GRC::MRCSubmitZone is
//! an alias of it. The boundary is measured at block times, which drift, so
//! near a boundary the zone can disagree briefly with what the network
//! actually accepts.
enum class MRCSubmitZone : int8_t
{
    UNKNOWN = 0,      //!< No interval derivable: no reward time and no beacon.
    REJECTED = 1,     //!< Interval under half: the network would not accept.
    ZERO_PAYOUT = 2,  //!< Accepted, but the fee takes the whole accrual.
    PAYABLE = 3,      //!< A positive net payout.
};

//! One atomic, node-side read of everything the MRC request page needs
//! (Phase 1d-i). Produced under a single cs_main hold so every field is
//! consistent with one chain tip — replacing MRCModel's former GUI-thread
//! reads of pindexBest / mempool / CreateMRC, which were annotated
//! EXCLUSIVE_LOCKS_REQUIRED(cs_main) but ran holding nothing (the annotation is
//! invisible across the Qt slot boundary) and raced. All fields are pointer-free
//! value types; the GUI classifies them into display status without touching any
//! core state.
struct MRCSnapshot
{
    //! Node is not yet synced (OutOfSyncByAge()); the rest of the snapshot below
    //! is unpopulated and the request page should show the out-of-sync state.
    bool out_of_sync = false;

    //! Best-chain height at the instant of the snapshot.
    int block_height = 0;

    //! The MRC block-version gate (IsV12Enabled(height)) is active. When false,
    //! MRC is not yet available at this height and the CreateMRC / queue fields
    //! are unpopulated.
    bool block_version_valid = false;

    //! Per-block MRC output cap (GetMRCOutputLimit), i.e. how many MRCs a block
    //! can pay; drives the "queue full / past pay limit" classification.
    int output_limit = 0;

    //! The minimum-fee trial CreateMRC (fee = 0 run) raised GRC::MRC_error —
    //! e.g. no positive research reward pending; \p create_error_msg carries its
    //! text. Mirrors MRCModel::refresh()'s first CreateMRC, so the GUI applies it
    //! before the zero-payout / excessive-fee checks (it may be overridden by
    //! them).
    bool create_error = false;
    std::string create_error_msg;

    //! The boosted trial CreateMRC (second run, only attempted when the caller
    //! passed a non-zero fee boost) raised GRC::MRC_error — e.g. the boosted fee
    //! exceeds the research reward. Mirrors refresh()'s rerun, so the GUI applies
    //! it after the excessive-fee check (overriding it, as the node's authority
    //! on fee validity).
    bool boosted_fee_error = false;
    std::string boosted_fee_error_msg;

    //! Trial CreateMRC results. \p min_fee is the required minimum; \p fee is the
    //! total the caller requested (min_fee + fee boost, or 0 when no boost) — the
    //! intended value, never the minimum CreateMRC may reset an out-of-range fee
    //! to. \p reward is the research reward the MRC would claim. min_fee == reward
    //! marks the zero-payout interval (too soon); fee > reward marks an excessive
    //! boost.
    CAmount reward = 0;
    CAmount min_fee = 0;
    CAmount fee = 0;

    //! Fee-ordered mempool MRC queue (mempool.GetMRCQueue()) evaluated against
    //! this request's fee. \p queue_length is the total pending MRC count; \p pos
    //! is this request's 0-based position: the number of entries ahead of this
    //! CPID's own entry (all entries when it has none) whose fee is at least this
    //! request's, so a tie counts (GRC::MeasureMRCQueue); \p found_in_queue is
    //! true if this CPID's MRC is already pending. The fees bound the queue for
    //! the fee-boost UI: head (highest), tail (lowest), and pay-limit (the fee at
    //! min(queue_length, output_limit) - 1, an estimate of the last paid slot,
    //! see GRC::MRCQueuePosition; capped at the head fee; the head fee when there
    //! is no such slot, so 0 for an empty queue).
    int queue_length = 0;
    int pos = 0;
    bool found_in_queue = false;
    CAmount queue_head_fee = 0;
    CAmount queue_tail_fee = 0;
    CAmount queue_pay_limit_fee = 0;

    //! The wallet's mature balance (CWallet::GetBalance()), for the page's check
    //! that a claim has at least 1 GRC mature, so the GUI needs no getBalance()
    //! of its own. Read only when synced and researcher_eligible, before the
    //! version gate, as that check is; 0 otherwise.
    CAmount mature_balance = 0;

    //! Decision-support data for the claim page, computed on the node from the
    //! fields above so the GUI runs no arithmetic on chain or consensus state.
    //! Populated wherever the trial and queue fields are; the defaults
    //! otherwise.
    //!
    //! Seconds until a new claim pays a positive amount
    //! (GRC::MRCSecondsUntilPayable); -1 when no estimate is possible, e.g. a
    //! researcher with no accrual account entry. Zero means payable now, not
    //! fee-free: the fee schedule still applies.
    int64_t seconds_until_payable = -1;

    //! What submitting now would do, consensus-wise: see MRCSubmitZone.
    MRCSubmitZone submit_zone = MRCSubmitZone::UNKNOWN;

    //! True when a claim at this request's fee fits the next paying block's
    //! fee-ranked slots: the queue holds no more than output_limit entries or
    //! the request's fee reaches the pay-limit fee. An approximation on three
    //! counts: this queue ranks by raw fee while stakers select by fee rate,
    //! a block pays only what its staker elects to include, and a block
    //! carrying a superblock pays no MRCs at all. There is no multi-block
    //! queue: an MRC is payable only in the block after its anchor, and an
    //! unpaid MRC is swept when the next block connects.
    bool within_pay_window = false;

    //! The network's foundation side-stake address (FoundationSideStakeAddress()
    //! encoded), which receives the foundation share of every MRC fee. A network
    //! constant filled wherever the snapshot is built, so the GUI can recognise
    //! the foundation output among the wallet's own transaction records without
    //! reaching into consensus state.
    std::string foundation_address;
};

//! Result of an MRC submission (Phase 1d-i).
struct MRCSubmitResult
{
    //! The contract was created and broadcast.
    bool success = false;

    //! Failure text when \p success is false (empty otherwise).
    std::string error;

    //! Height at submission, and the submitted MRC's research subsidy — the GUI
    //! retains both to detect a later stale/unbound MRC (accrual >= subsidy after
    //! the block advanced) without any further core read.
    int submitted_height = 0;
    CAmount research_subsidy = 0;

    //! Only for submitConfirmed(): the claim rebuilt now no longer meets the terms
    //! the user confirmed, so nothing was broadcast (\p success is false and \p
    //! error says why). \p fresh_fee and \p fresh_reward are the total fee and
    //! research reward of the rebuilt claim, for the user to confirm again.
    bool terms_changed = false;
    CAmount fresh_fee = 0;
    CAmount fresh_reward = 0;
};

//! The MRC fee split of ONE claim of a block, computed node-side from the
//! block's MRC contracts. The claim is identified exactly - never by amount,
//! which is not unique when a block pays several claims - so a wallet that
//! received or paid one claim of a multi-claim block sees that claim's fee
//! split, not the block's aggregate over every researcher.
struct MRCBlockFees
{
    //! True when the transaction and the claim's contract both resolved; the
    //! fields below are meaningless when they did not (the caller shows N/A).
    bool found = false;

    CAmount foundation_fees = 0;
    CAmount staker_fees = 0;
    CAmount net_paid_to_researchers = 0;
};

//! Called when the node's pending-MRC set changes (uiInterface.MRCChanged).
using MRCChangedFn = std::function<void()>;

//! The Manual Research Claim boundary (Phase 1d-i). Gives the GUI an atomic
//! snapshot of MRC eligibility / queue state and a submit command, so no
//! GUI-side MRC code touches core state or carries cs_main annotations.
class MRC
{
public:
    virtual ~MRC() = default;

    //! Atomic node-side snapshot at the given fee boost. \p wallet_locked (the
    //! GUI's WalletModel encryption state) is one source of CreateMRC's no_sign
    //! flag: the trial claim is built unsigned when it is set, and when the
    //! wallet itself is locked or unlocked for staking only, since a wallet that
    //! cannot use its keys cannot sign. \p
    //! researcher_eligible is the GUI's active-beacon / not-noncruncher /
    //! not-pool determination (owned by ResearcherModel, migrated in 1d-iv); when
    //! false the snapshot skips the trial CreateMRC (which would otherwise throw
    //! MRC_error on every block for a non-researcher) and the queue scan, leaving
    //! those fields defaulted. Taken under one cs_main hold; see MRCSnapshot.
    virtual MRCSnapshot snapshot(CAmount fee_boost, bool wallet_locked,
                                 bool researcher_eligible) = 0;

    //! Create a fresh, signed MRC at the given fee boost and broadcast it, under
    //! cs_main + cs_wallet. Re-creating here (rather than resubmitting the
    //! snapshot's trial claim) keeps the whole submit atomic and avoids
    //! marshaling the contract payload. The caller must have unlocked the wallet
    //! first (\p wallet_locked false); a locked wallet yields an error result.
    virtual MRCSubmitResult submit(CAmount fee_boost, bool wallet_locked) = 0;

    //! As submit(), but carrying the terms the user confirmed: the total fee they
    //! agreed to pay and the net payout (reward less fee) they agreed to receive.
    //! The claim is rebuilt under cs_main + cs_wallet and broadcast only if the
    //! user pays no more and receives no less (GRC::MRCTermsHold); otherwise
    //! nothing is broadcast and the result has \p terms_changed with the fresh
    //! fee and reward to confirm again.
    virtual MRCSubmitResult submitConfirmed(CAmount fee_boost, bool wallet_locked,
                                            CAmount confirmed_fee, CAmount confirmed_net) = 0;

    //! Live out-of-sync (OutOfSyncByAge) reading. Separate from the snapshot's
    //! cached out_of_sync because this check is purely time-based
    //! (GetAdjustedTime() - g_previous_block_time) and can flip true with no new
    //! block or MRCChanged event: the GUI's status display queries it on demand
    //! so it never reports VALID while the node has aged out of sync.
    virtual bool isOutOfSync() = 0;

    //! Resolve a payment row of the MRC history to its claim's fee split.
    //! \p txid is the staking transaction and \p vout the output index the
    //! row's record carries. A block pays its claims from a tail of the
    //! staking transaction's outputs; which claim an output of that tail
    //! pays is answered by payout destination, never by position into a list
    //! and never by amount: the node re-derives each of the block's MRC
    //! contracts' payout address from the contract's own CPID beacon and
    //! matches it to the output (GRC::MRCClaimPaidByOutput holds the rule
    //! and its deterministic same-address tie-break). Found = false when the
    //! transaction, its block, or the contract does not resolve (the caller
    //! shows N/A); the split exists for every MRC-paying block regardless of
    //! which wallet staked it.
    virtual MRCBlockFees getBlockMrcFees(const uint256& txid, unsigned int vout) = 0;

    //! Subscribe to the node's MRCChanged notification (the mempool MRC set
    //! changed) — the GUI re-snapshots on it.
    virtual std::unique_ptr<Handler> handleMRCChanged(MRCChangedFn fn) = 0;

    //! LOCAL ONLY: not served over capnp (no ordinal), so no peer can call it,
    //! and the GUI's proxy keeps this default, which does nothing. Binds this to
    //! the IPC connection it is served on, so what it runs under the client's
    //! capability reads the IPC capability for that connection: none once the
    //! connection has closed (see Wallet::bindConnectionScope). The serving Init
    //! calls it once, before handing it out.
    virtual void bindConnectionScope(std::shared_ptr<ConnectionScope> /*scope*/) {}
};

//! Return an in-process MRC interface over the node's single wallet, which must
//! outlive the returned object.
std::unique_ptr<MRC> MakeMRC(CWallet* wallet);


// Marshalability pins (interfaces/marshal.h): each DTO above must stay a
// copyable value type the node side can fill and ship across the boundary.
INTERFACES_ASSERT_MARSHALABLE(MRCSnapshot);
INTERFACES_ASSERT_MARSHALABLE(MRCSubmitResult);
INTERFACES_ASSERT_MARSHALABLE(MRCBlockFees);
} // namespace interfaces

#endif // GRIDCOIN_INTERFACES_MRC_H
