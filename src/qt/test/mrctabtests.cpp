// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/test/mrctabtests.h"

#include "qt/bitcoinunits.h"
#include "qt/mrcpage.h"
#include "uint256.h"

#include <limits>
#include <vector>

//!
//! \file mrctabtests.cpp
//! \brief The MRC tab presentation layer's deterministic core: the
//! floor(4 f / 5) inversion behind the derived staker fee share (both
//! owner-validated mainnet examples), and BuildMrcHistoryRows' grouping
//! rules -- the single-payment staker-share derivation, the multi-claim
//! omission rule, the foundation-output disambiguation, the request rows
//! and the newest-first order.
//!

namespace {

const std::string kFoundationAddress = "fndTestAddress111111111111111111111";

//! A Generated stake sub-record of tx \p hash at output \p vout: a payment
//! pays \p value to \p address (received as a credit, sent as a debit).
TransactionRecord StakeRecord(const uint256& hash, int64_t time, unsigned int vout,
                              GRC::MinedType generated_type, const std::string& address,
                              CAmount value, bool received)
{
    TransactionRecord rec(hash, time, TransactionRecord::Generated, address,
                          received ? 0 : -value, received ? value : 0, vout);
    rec.status.generated_type = generated_type;
    return rec;
}

QString TestTypeText(const TransactionRecord& rec)
{
    switch (rec.type) {
    case TransactionRecord::MRC:
        return QStringLiteral("Manual Rewards Claim Request");
    case TransactionRecord::Generated:
        return rec.status.generated_type == GRC::MinedType::MRC_RCV
            ? QStringLiteral("MRC Payment Received")
            : QStringLiteral("MRC Payment Sent");
    default:
        return QStringLiteral("Other");
    }
}

} // namespace

void MrcTabTests::feeSplitWorkedExamples()
{
    // Mainnet stake 10/01/2026 (prototype row, F = 26.11607813):
    // fee 32.64509767, staker share 6.52901954.
    const auto one = MrcFeeSplitFromFoundation(2611607813);
    QVERIFY(one.has_value());
    QCOMPARE(one->first, CAmount{3264509767});
    QCOMPARE(one->second, CAmount{652901954});

    // Mainnet stake 11/18/2026 (prototype row, F = 1354.13096324):
    // fee 1692.66370405, staker share 338.53274081. The smallest f with
    // floor(4 f / 5) == F, which is where ceil(5 F / 4) lands exactly on an
    // integer -- f + 1 shares the same floor value, so "smallest" is the
    // deterministic rule the owner's figures follow.
    const auto two = MrcFeeSplitFromFoundation(135413096324);
    QVERIFY(two.has_value());
    QCOMPARE(two->first, CAmount{169266370405});
    QCOMPARE(two->second, CAmount{33853274081});
}

void MrcTabTests::feeSplitInvertsFloorFourFifths()
{
    const CAmount cases[] = {0, 1, 2, 3, 4, 5, 2611607813, 135413096324, 90000000000000000};

    for (const CAmount foundation : cases) {
        const auto split = MrcFeeSplitFromFoundation(foundation);
        QVERIFY2(split.has_value(), qPrintable(QString("no split for %1").arg(foundation)));
        // The derived fee must reproduce the foundation aggregate under the
        // consensus allocation, and the staker share is the remainder.
        QCOMPARE(4 * split->first / 5, foundation);
        QCOMPARE(split->first - split->second, foundation);
        QVERIFY(split->second >= 0);
    }

    // Negative input and an input whose 5x would overflow are refused.
    QVERIFY(!MrcFeeSplitFromFoundation(-1).has_value());
    QVERIFY(!MrcFeeSplitFromFoundation(std::numeric_limits<CAmount>::max()).has_value());
}

void MrcTabTests::historySingleClaimDerivesStakerShare()
{
    const uint256 tx = uint256S("2643d95900000000000000000000000000000000000000000000000000000001");
    const CAmount foundation = 2611607813;   // 26.11607813
    const CAmount payment = 34092968208;     // 340.92968208

    // Own stake: the foundation fee output and the single MRC payment output
    // are both visible as Generated records of the transaction.
    std::vector<TransactionRecord> records{
        StakeRecord(tx, 1000, 2, GRC::MinedType::POR_SIDE_STAKE_SEND, kFoundationAddress, foundation, false),
        StakeRecord(tx, 1000, 3, GRC::MinedType::MRC_SEND, "rEsEaRcHeR1111111111111111111111", payment, false),
    };

    const std::vector<MrcHistoryRow> rows =
        BuildMrcHistoryRows(records, kFoundationAddress, BitcoinUnits::BTC, TestTypeText);

    // One row per claim, not per record: the foundation record is bookkeeping.
    QCOMPARE(rows.size(), size_t{1});
    QCOMPARE(static_cast<int>(rows[0].kind), static_cast<int>(MrcHistoryRowKind::PaymentSent));
    QCOMPARE(rows[0].type_text, QStringLiteral("MRC Payment Sent"));
    QCOMPARE(rows[0].amount_satoshis, -payment);
    QCOMPARE(rows[0].amount_text,
             BitcoinUnits::formatWithUnit(BitcoinUnits::BTC, -payment, true));

    // Exactly one payment output -> the full triple, staker first.
    QCOMPARE(rows[0].components.size(), size_t{3});
    QCOMPARE(QString::fromLatin1(rows[0].components[0].label), QString::fromLatin1(MRC_STAKER_FEES_LABEL));
    QCOMPARE(rows[0].components[0].satoshis, CAmount{652901954});
    QCOMPARE(QString::fromLatin1(rows[0].components[1].label), QString::fromLatin1(MRC_FOUNDATION_FEES_LABEL));
    QCOMPARE(rows[0].components[1].satoshis, foundation);
    QCOMPARE(QString::fromLatin1(rows[0].components[2].label), QString::fromLatin1(MRC_NET_PAID_TO_RESEARCHERS_LABEL));
    QCOMPARE(rows[0].components[2].satoshis, payment);

    // A payment received in someone else's stake carries no component line:
    // the foundation output of that transaction is not the receiver's, so it
    // is not a record and F is not derivable GUI-side.
    const uint256 foreign = uint256S("2643d95900000000000000000000000000000000000000000000000000000002");
    std::vector<TransactionRecord> received{
        StakeRecord(foreign, 2000, 3, GRC::MinedType::MRC_RCV, "rEsEaRcHeR1111111111111111111111", 1216230330, true),
    };
    const std::vector<MrcHistoryRow> received_rows =
        BuildMrcHistoryRows(received, kFoundationAddress, BitcoinUnits::BTC, TestTypeText);
    QCOMPARE(received_rows.size(), size_t{1});
    QCOMPARE(static_cast<int>(received_rows[0].kind), static_cast<int>(MrcHistoryRowKind::PaymentReceived));
    QCOMPARE(received_rows[0].amount_satoshis, CAmount{1216230330});
    QVERIFY(received_rows[0].components.empty());
}

void MrcTabTests::historyMultiClaimOmitsStakerShare()
{
    const uint256 tx = uint256S("e30255bc00000000000000000000000000000000000000000000000000000001");
    const CAmount foundation = 135413096324; // 1354.13096324
    const CAmount first = 843387602335;      // 8433.87602335
    const CAmount second = 2000;

    std::vector<TransactionRecord> records{
        StakeRecord(tx, 1000, 2, GRC::MinedType::POR_SIDE_STAKE_SEND, kFoundationAddress, foundation, false),
        StakeRecord(tx, 1000, 3, GRC::MinedType::MRC_SEND, "rEsEaRcHeR1111111111111111111111", first, false),
        StakeRecord(tx, 1000, 4, GRC::MinedType::MRC_SEND, "oThErS22222222222222222222222222", second, false),
    };

    const std::vector<MrcHistoryRow> rows =
        BuildMrcHistoryRows(records, kFoundationAddress, BitcoinUnits::BTC, TestTypeText);

    QCOMPARE(rows.size(), size_t{2});
    for (const MrcHistoryRow& row : rows) {
        // >= 2 payment outputs: the per-claim fee is not separable from the
        // foundation aggregate, so the staker component is omitted and only
        // the foundation and net-aggregate components remain.
        QCOMPARE(row.components.size(), size_t{2});
        QCOMPARE(QString::fromLatin1(row.components[0].label), QString::fromLatin1(MRC_FOUNDATION_FEES_LABEL));
        QCOMPARE(row.components[0].satoshis, foundation);
        QCOMPARE(QString::fromLatin1(row.components[1].label), QString::fromLatin1(MRC_NET_PAID_TO_RESEARCHERS_LABEL));
        QCOMPARE(row.components[1].satoshis, first + second);
    }
}

void MrcTabTests::historyGroupsRequestsAndOrdersNewestFirst()
{
    const uint256 stake = uint256S("e30255bc00000000000000000000000000000000000000000000000000000002");
    const uint256 request = uint256S("e30255bc00000000000000000000000000000000000000000000000000000003");

    TransactionRecord own_request(request, 1000, TransactionRecord::MRC,
                                  "bUrN111111111111111111111111111111", -1100000, 0, 0);

    std::vector<TransactionRecord> records{
        own_request,
        // Not an MRC row: a plain stake return, present for grouping only.
        StakeRecord(stake, 2000, 1, GRC::MinedType::POR, "sTaKeR11111111111111111111111111", 5000, true),
        StakeRecord(stake, 2000, 2, GRC::MinedType::POR_SIDE_STAKE_SEND, kFoundationAddress, 2611607813, false),
        StakeRecord(stake, 2000, 3, GRC::MinedType::MRC_SEND, "rEsEaRcHeR1111111111111111111111", 34092968208, false),
    };

    // Fed oldest-first: the rail's order is newest-first regardless.
    const std::vector<MrcHistoryRow> rows =
        BuildMrcHistoryRows(records, kFoundationAddress, BitcoinUnits::BTC, TestTypeText);

    QCOMPARE(rows.size(), size_t{2});
    QCOMPARE(static_cast<int>(rows[0].kind), static_cast<int>(MrcHistoryRowKind::PaymentSent));
    QCOMPARE(rows[0].time, int64_t{2000});
    QCOMPARE(rows[0].components.size(), size_t{3});
    QCOMPARE(static_cast<int>(rows[1].kind), static_cast<int>(MrcHistoryRowKind::ClaimRequest));
    QCOMPARE(rows[1].time, int64_t{1000});
    QCOMPARE(rows[1].type_text, QStringLiteral("Manual Rewards Claim Request"));
    // A request row is not a stake event: no component line.
    QVERIFY(rows[1].components.empty());
    QCOMPARE(rows[1].amount_satoshis, CAmount{-1100000});
}
