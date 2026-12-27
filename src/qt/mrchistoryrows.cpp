// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "mrchistoryrows.h"

#include <tinyformat.h>

#include <map>
#include <set>
#include <string>
#include <utility>

std::string MrcFeesCacheKey(const uint256& txid, unsigned int vout)
{
    return txid.GetHex() + ":" + strprintf("%u", vout);
}

std::vector<MrcHistoryRow> BuildMrcHistoryRows(
    const std::vector<TransactionRecord>& records,
    const MrcFeesLookup& fees_for)
{
    // A self-paid claim (the staker is also the researcher) lands as both a
    // send and a receive record of the one output. Collect the receive keys
    // first so the send twin can be dropped below. The key carries the
    // output index: twins share hash, address and vout, while two distinct
    // MRC outputs of one stake must never collide.
    std::set<std::string> selfpaid;

    for (const auto& record : records) {
        if (record.type == TransactionRecord::Generated
            && record.status.generated_type == GRC::MinedType::MRC_RCV) {
            selfpaid.insert(record.hash.GetHex() + ":" + record.address + ":"
                            + strprintf("%u", record.vout));
        }
    }

    std::vector<MrcHistoryRow> rows;

    for (const auto& record : records) {
        MrcHistoryRow row;
        row.txid = record.hash;
        row.vout = record.vout;
        row.time = record.time;
        row.address = record.address;

        if (record.type == TransactionRecord::Generated) {
            if (record.status.generated_type == GRC::MinedType::MRC_RCV) {
                row.kind = MrcHistoryRowKind::Received;
            } else if (record.status.generated_type == GRC::MinedType::MRC_SEND) {
                if (selfpaid.count(record.hash.GetHex() + ":" + record.address + ":"
                                + strprintf("%u", record.vout))) {
                    continue; // self-paid claim: the receive row covers it
                }
                row.kind = MrcHistoryRowKind::Paid;
            } else {
                continue; // an ordinary stake output: not MRC history
            }

            // The split of THIS row's claim, keyed by the row's exact output
            // index. Until it resolves the page shows N/A fee lines; the
            // headline of a paid row is the staker's share of the claim's
            // fee, so it waits on the split too: a placeholder 0 with
            // headline_known false, which the page renders as N/A.
            if (fees_for) {
                row.fees = fees_for(record.hash, record.vout);
            }

            row.headline = row.kind == MrcHistoryRowKind::Received
                ? record.credit
                : (row.fees ? row.fees->staker_fees : CAmount{0});

            row.headline_known = row.kind != MrcHistoryRowKind::Paid
                                 || row.fees.has_value();
        } else if (record.type == TransactionRecord::MRC) {
            row.kind = MrcHistoryRowKind::ClaimRequest;
            row.headline = record.credit + record.debit;
        } else {
            continue;
        }

        rows.push_back(std::move(row));
    }

    return rows;
}
