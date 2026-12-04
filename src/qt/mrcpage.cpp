// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/mrcpage.h"

#include "bitcoinunits.h"

#include <algorithm>
#include <limits>
#include <map>

std::vector<MrcPageSection> MrcPageSections()
{
    return {MrcPageSection::QueueFees,
            MrcPageSection::ClaimTiming,
            MrcPageSection::Controls,
            MrcPageSection::History};
}

QString MrcHistoryRow::components_text() const
{
    QString out;

    for (const MrcFeeComponent& component : components) {
        if (!out.isEmpty()) {
            out += QStringLiteral(" \u00b7 ");
        }
        out += QString::fromLatin1(component.label) + QLatin1Char(' ') + component.value;
    }

    return out;
}

std::optional<std::pair<CAmount, CAmount>> MrcFeeSplitFromFoundation(CAmount foundation_sat)
{
    if (foundation_sat < 0 || foundation_sat > std::numeric_limits<CAmount>::max() / 5) {
        return std::nullopt;
    }

    // f = ceil(5 F / 4) is the smallest integer with floor(4 f / 5) >= F, and
    // because ceil(x) < x + 1 it also satisfies 4 f / 5 < F + 5/4 with
    // f < 5 (F + 1) / 4, so floor(4 f / 5) == F exactly. The two factors of
    // 4 in the check stay in range: 4 f <= 5 F + 3.
    const CAmount fee = (5 * foundation_sat + 3) / 4;

    if (4 * fee / 5 != foundation_sat) {
        return std::nullopt;
    }

    return std::make_pair(fee, fee - foundation_sat);
}

namespace {

//! Per-stake-event bookkeeping the component lines are derived from, keyed by
//! the containing transaction. Payments are the MRC payment outputs visible
//! to this wallet; the foundation output is only visible when this wallet
//! staked the block (then every non-own output is a record).
struct MrcStakeGroup
{
    std::vector<uint32_t> payment_indices; //!< indices into the row vector
    CAmount net_paid = 0;                  //!< aggregate of the payments, satoshis
    CAmount foundation = 0;
    bool foundation_seen = false;
};

} // namespace

std::vector<MrcHistoryRow> BuildMrcHistoryRows(const std::vector<TransactionRecord>& records,
                                               const std::string& foundation_address,
                                               int display_unit,
                                               const MrcTypeTextFn& type_text)
{
    std::vector<MrcHistoryRow> rows;
    std::map<uint256, MrcStakeGroup> groups;

    // First pass: classify every record. Foundation and payment outputs
    // belong to the generated sub-records of the containing coinstake, so the
    // group bookkeeping reads the whole record set, not only the rows kept.
    for (const TransactionRecord& rec : records) {
        MrcStakeGroup& group = groups[rec.hash];

        if (rec.type == TransactionRecord::Generated) {
            if (rec.status.generated_type == GRC::MinedType::MRC_RCV
                    || rec.status.generated_type == GRC::MinedType::MRC_SEND) {
                group.net_paid += rec.credit > 0 ? rec.credit : -rec.debit;
            } else if (!foundation_address.empty()
                    && rec.address == foundation_address
                    && (rec.status.generated_type == GRC::MinedType::POS_SIDE_STAKE_SEND
                        || rec.status.generated_type == GRC::MinedType::POR_SIDE_STAKE_SEND)) {
                // The block's aggregate foundation fee output, paid to
                // FoundationSideStakeAddress() (see src/rpc/blockchain.cpp for
                // the mrc_foundation_fees name of the same figure).
                group.foundation += rec.credit > 0 ? rec.credit : -rec.debit;
                group.foundation_seen = true;
            }
        }
    }

    // Second pass: one row per claim. Payment records carry their output's
    // signed value; the wallet's own claim requests are their own rows.
    for (const TransactionRecord& rec : records) {
        MrcHistoryRow row;
        row.time = rec.time;
        row.address = QString::fromStdString(rec.address);

        if (rec.type == TransactionRecord::Generated) {
            if (rec.status.generated_type == GRC::MinedType::MRC_RCV) {
                row.kind = MrcHistoryRowKind::PaymentReceived;
                row.amount_satoshis = rec.credit;
            } else if (rec.status.generated_type == GRC::MinedType::MRC_SEND) {
                row.kind = MrcHistoryRowKind::PaymentSent;
                row.amount_satoshis = rec.debit;
            } else {
                continue;
            }

            groups[rec.hash].payment_indices.push_back(static_cast<uint32_t>(rows.size()));
        } else if (rec.type == TransactionRecord::MRC) {
            row.kind = MrcHistoryRowKind::ClaimRequest;
            row.amount_satoshis = rec.credit + rec.debit;
        } else {
            continue;
        }

        row.amount_text = BitcoinUnits::formatWithUnit(display_unit,
                                                       row.amount_satoshis, true /*plussign*/);
        if (type_text) {
            row.type_text = type_text(rec);
        }

        rows.push_back(std::move(row));
    }

    // Third pass: the per-row component lines. A payment row carries them
    // only when its stake event's foundation output is visible to this
    // wallet; the staker share only when exactly one payment output makes the
    // per-claim fee separable from the foundation aggregate.
    for (const auto& [hash, group] : groups) {
        if (group.payment_indices.empty() || !group.foundation_seen) {
            continue;
        }

        std::optional<std::pair<CAmount, CAmount>> split;
        if (group.payment_indices.size() == 1) {
            split = MrcFeeSplitFromFoundation(group.foundation);
        }

        for (uint32_t index : group.payment_indices) {
            MrcHistoryRow& row = rows[index];

            if (split) {
                row.components.push_back({MRC_STAKER_FEES_LABEL, split->second,
                                          BitcoinUnits::formatWithUnit(display_unit, split->second)});
            }
            row.components.push_back({MRC_FOUNDATION_FEES_LABEL, group.foundation,
                                      BitcoinUnits::formatWithUnit(display_unit, group.foundation)});
            row.components.push_back({MRC_NET_PAID_TO_RESEARCHERS_LABEL, group.net_paid,
                                      BitcoinUnits::formatWithUnit(display_unit, group.net_paid)});
        }
    }

    // Newest first, the rail's order. The fetch is already date-sorted, but
    // grouping and the coinstake sub-record order can interleave events.
    std::stable_sort(rows.begin(), rows.end(),
                     [](const MrcHistoryRow& a, const MrcHistoryRow& b) {
                         return a.time > b.time;
                     });

    return rows;
}
