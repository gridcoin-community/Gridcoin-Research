// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_MRCPAGE_H
#define BITCOIN_QT_MRCPAGE_H

#include "amount.h"
#include "interfaces/wallet_tx_record.h"

#include <QString>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

//!
//! \file mrcpage.h
//! \brief The front-end-agnostic presentation layer of the MRC tab.
//!
//! This header is the contract between the MRC data and whichever front end
//! presents the tab: the Qt Widgets front end today (MrcTabPage), QML later.
//! It defines the page structure (the navigation entry, the section order and
//! the controls), the history-row view-model every front end consumes, and the
//! pure-integer helper that derives the fee components from the foundation
//! output. It includes no QWidget header: only QtCore (QString) and the
//! Qt-free interfaces DTOs.
//!
//! Translation stays in the front end. The rows' type strings arrive through
//! MrcTypeTextFn, so they remain the wallet's existing strings — the Widgets
//! front end supplies TransactionTableModel::formatRole(rec, Type,
//! Qt::DisplayRole) — and the section titles are chosen by the front end from
//! the section ids, never stored translated (or untranslated) here.
//!

//! The MRC page's sections, in display order. The front end maps each id to
//! its title: "Queue & fees" for QueueFees and "MRC History" for History (the
//! two owner-approved headers); Controls has no title.
//!
//! ClaimTiming is an extension point, not a rendered section: the claim-decision
//! timing rows (claim cooldown status, fee fits next block's pay slots, "Time
//! until a claim pays a positive amount" vs "Estimated time to stake (63%
//! chance)") need the MRCSnapshot timing fields (seconds_until_payable and the
//! pay-window/zone fields), which do NOT exist on this base — they land with
//! PR #3615, targeting the same milestone, at the free MRCSnapshot ordinals
//! @18 onward. A front end must not render ClaimTiming until those fields are
//! reachable through interfaces::MRC; this base deliberately renders the tab
//! without them rather than inventing the timing data.
enum class MrcPageSection
{
    QueueFees,
    ClaimTiming,
    Controls,
    History
};

//! The sections the MRC page defines, in display order. ClaimTiming sits
//! between QueueFees and Controls as the #3615 extension point (see above).
std::vector<MrcPageSection> MrcPageSections();

//! The controls the MRC page's controls row defines (the owner-approved
//! prototype set: no OK/Close). The front end instantiates and wires them.
enum class MrcControl
{
    FeeBoostField,   //!< the "MRC Fee Boost" amount field
    UpdateButton,    //!< asks the node to push its MRC state now
    SubmitButton,    //!< submits the claim under the confirmed terms
    WarningMarker    //!< marker with the refusal/error text as its detail
};

//! The kind of an MRC history row. One row per claim: a payment output of a
//! stake event (received or sent) or one of the wallet's own claim requests.
//! The front end renders the type string through MrcTypeTextFn; the approved
//! MRC-tab wording is "MRC Received", "MRC Paid" and "Manual Rewards Claim
//! Request" (the transaction table's own strings stay as they are).
enum class MrcHistoryRowKind
{
    PaymentReceived,
    PaymentSent,
    ClaimRequest
};

//! The component-line labels, mandated to match the RPC field names of
//! src/rpc/blockchain.cpp. Not translated (owner-approved verbatim set).
inline constexpr const char* MRC_STAKER_FEES_LABEL = "mrc_staker_fees";
inline constexpr const char* MRC_FOUNDATION_FEES_LABEL = "mrc_foundation_fees";
inline constexpr const char* MRC_NET_PAID_TO_RESEARCHERS_LABEL = "mrc_net_paid_to_researchers";

//! One component of a history row's component line: the verbatim label, the
//! value in satoshis, and the same value formatted for display.
struct MrcFeeComponent
{
    const char* label = MRC_STAKER_FEES_LABEL;
    CAmount satoshis = 0;
    QString value;
};

//! The MRC History rail's row view-model: one claim, newest first. Typed so
//! any front end binds it directly (QTableView rows, a QML ListView delegate).
struct MrcHistoryRow
{
    //! The record's tx time, seconds since the epoch; the front end formats
    //! it with its own date utility (the Widgets page uses
    //! GUIUtil::dateTimeStr).
    int64_t time = 0;

    MrcHistoryRowKind kind = MrcHistoryRowKind::ClaimRequest;

    //! The translated type string, supplied by the front end through
    //! MrcTypeTextFn (empty if the front end gave no renderer).
    QString type_text;

    //! The record's address (the payment output's destination, or the claim
    //! request's). May be empty when the output has no extractable address.
    QString address;

    //! The signed net amount of this claim's output, formatted with the
    //! display unit and an explicit sign for positive values.
    CAmount amount_satoshis = 0;
    QString amount_text;

    //! The component line, empty when nothing is derivable (see
    //! BuildMrcHistoryRows): a claim request, or a stake event whose
    //! foundation output this wallet cannot see.
    std::vector<MrcFeeComponent> components;

    //! The component line as one string, "label value · label value ...",
    //! matching the prototype's per-row component line.
    QString components_text() const;
};

//! Renders a record's type string verbatim as the transaction table does.
//! The Widgets front end wires this to
//! TransactionTableModel::formatRole(&rec, TransactionTableModel::Type,
//! Qt::DisplayRole); a QML front end supplies its own renderer for the same
//! strings.
using MrcTypeTextFn = std::function<QString(const TransactionRecord&)>;

//! The MRC fee split derived from the foundation side-stake output.
//!
//! Consensus pays floor(4 f / 5) of a claimed MRC's fee f to the Foundation
//! side-stake address as the block's aggregate (miner.cpp: FoundationSide-
//! StakeAddress()), and the miner adds the staker's share f - floor(4 f / 5)
//! to its own stake output (vout[1].nValue += staker_fees) — the staker share
//! is never its own output, so it is only derivable. Given the foundation
//! output F in satoshis, the fee is the smallest integer f with
//! floor(4 f / 5) == F, i.e. ceil(5 F / 4) (validated to the satoshi on two
//! mainnet stakes: F = 26.11607813 -> staker 6.52901954, fee 32.64509767;
//! F = 1354.13096324 -> staker 338.53274081, fee 1692.66370405).
//!
//! \return {fee, staker share} in satoshis, or an empty optional when
//! \p foundation_sat is negative or the arithmetic would overflow.
std::optional<std::pair<CAmount, CAmount>> MrcFeeSplitFromFoundation(CAmount foundation_sat);

//!
//! \brief Group the wallet's MRC-related transaction records into the MRC
//! History rail's rows, newest first.
//!
//! \p records are the wallet's transaction records (a windowed-view fetch);
//! rows are built for the MRC payment outputs (status.generated_type
//! MRC_RCV / MRC_SEND, each output one claim) and for the wallet's own claim
//! requests (type TransactionRecord::MRC). Every other record is used only
//! for the per-transaction component bookkeeping below, and is skipped.
//!
//! The component line of a payment row:
//!  - mrc_net_paid_to_researchers is the aggregate of the stake event's MRC
//!    payment outputs visible to this wallet.
//!  - mrc_foundation_fees is the value of the output of the same transaction
//!    paying \p foundation_address (the block aggregate). It is visible only
//!    when this wallet staked the block (then every non-own output, foundation
//!    included, is a record), so a row for a payment received in someone
//!    else's stake carries no component line.
//!  - mrc_staker_fees is derived via MrcFeeSplitFromFoundation, and only when
//!    the stake event has exactly one MRC payment output: with >= 2 payments
//!    the per-claim fee is not separable from the foundation aggregate, so
//!    those rows show the foundation and net components only, with the staker
//!    component omitted.
//!
//! Amounts are formatted with \p display_unit (a BitcoinUnits::Unit) and an
//! explicit plus sign on positive values; type strings through \p type_text.
//! An empty \p foundation_address disables the foundation-output match.
//!
std::vector<MrcHistoryRow> BuildMrcHistoryRows(const std::vector<TransactionRecord>& records,
                                               const std::string& foundation_address,
                                               int display_unit,
                                               const MrcTypeTextFn& type_text);

#endif // BITCOIN_QT_MRCPAGE_H
