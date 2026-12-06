// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_QT_MRCHISTORYROWS_H
#define GRIDCOIN_QT_MRCHISTORYROWS_H

#include "amount.h"
#include "interfaces/wallet_tx_record.h"
#include "uint256.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

//! The MRC History rail's rows, derived from the wallet's transaction records
//! by pure functions with no widget in them, so the grouping and the
//! per-party attribution are testable without a GUI and reusable by a second
//! front end. Formatting (dates, amounts, translations) stays in the page.

enum class MrcHistoryRowKind
{
    Received,      //!< A claim this wallet received the payout of.
    Paid,          //!< A claim this wallet's stake paid.
    ClaimRequest,  //!< This wallet's own submitted claim request.
};

//! The three parties the one claim's MRC fee money divides between, in
//! satoshis: the Foundation side-stake share, the staker's remainder, and the
//! net paid to the researcher. The page labels them Foundation / Staker /
//! Researcher(s).
struct MrcHistoryRowFees
{
    CAmount foundation_fees = 0;
    CAmount staker_fees = 0;
    CAmount net_paid_to_researchers = 0;
};

//! One row of the rail. MRC money only: ordinary stake and reward outputs
//! are not rows, and the headline is never the whole stake.
struct MrcHistoryRow
{
    //! The staking transaction the record belongs to, and the output index
    //! the record carries. Together they identify the claim exactly - the
    //! node matches the output's payout destination against the payout
    //! address the block's own MRC contracts derive, never a list position
    //! and never an amount - and are the key the page resolves this row's
    //! fee split with (interfaces::MRC::getBlockMrcFees).
    uint256 txid;
    unsigned int vout = 0;

    MrcHistoryRowKind kind = MrcHistoryRowKind::ClaimRequest;

    //! The record's time, seconds since the epoch; the page formats it.
    int64_t time = 0;

    //! The record's address (the payment output's destination, or the claim
    //! request's). May be empty when the output has no extractable address.
    std::string address;

    //! The headline in satoshis: on a Received row the payout credited to
    //! this wallet; on a Paid row the staker share of this claim's fee (the
    //! payout left the wallet, the fee stayed with it) - a placeholder 0
    //! while the split is unresolved, see headline_known; on a claim-request
    //! row the record's net.
    CAmount headline = 0;

    //! False when the headline is a placeholder rather than a figure: a
    //! Paid row whose fee split has not resolved. The page renders that
    //! headline as N/A, like the fee lines beside it, instead of a 0 the
    //! wallet never had. Every other row is known when built.
    bool headline_known = true;

    //! The claim's fee split, once resolved; empty while the worker is
    //! still fetching it, or when it does not resolve (the page shows N/A).
    std::optional<MrcHistoryRowFees> fees;
};

//! Resolves one row's fee split from the page's cache: an exact hit or
//! nothing. Never blocks - a miss is answered as unresolved and refreshed
//! when the worker's batch lands.
using MrcFeesLookup =
    std::function<std::optional<MrcHistoryRowFees>(const uint256&, unsigned int)>;

//! Groups fetched MRC-view records (newest first) into rail rows. Rows are
//! built for the MRC payment outputs (generated_type MRC_RCV / MRC_SEND -
//! one output, one claim) and for the wallet's own claim requests
//! (TransactionRecord::MRC); every other record - ordinary stake outputs,
//! sidestakes, non-MRC traffic - is skipped.
//!
//! A claim this wallet's own stake paid lands as two records of the one
//! output, a send and a receive; the receive is the truth of what the wallet
//! kept, so the send twin is dropped (the Received, not Paid, row shows).
//!
//! \p fees_for answers each payment row's split from the caller's cache;
//! unresolved rows keep an empty fees, and the caller requests them.
std::vector<MrcHistoryRow> BuildMrcHistoryRows(
    const std::vector<TransactionRecord>& records,
    const MrcFeesLookup& fees_for);

//! The fee-split cache key for one row: the block is fixed by the txid, the
//! claim by its output index.
std::string MrcFeesCacheKey(const uint256& txid, unsigned int vout);

#endif // GRIDCOIN_QT_MRCHISTORYROWS_H
