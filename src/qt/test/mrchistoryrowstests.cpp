// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/test/mrchistoryrowstests.h"

#include "amount.h"
#include "interfaces/wallet_tx_record.h"
#include "qt/mrchistoryrows.h"
#include "uint256.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace {

const uint256 STAKE_TX = uint256S(
    "e30255bc4fa88c3c0bc5262884a140a565d7983ae6ab2a7411c19b20cd7e765b");
const uint256 OTHER_TX = uint256S(
    "11111cf390012b7bb0e5d1d97a83e1b78f71810b6cf6be0b065e0346d0e9a35f");

TransactionRecord StakeOutput(unsigned int vout, GRC::MinedType type,
                              CAmount credit, CAmount debit,
                              const std::string& address = "SXXk3WgvKEaTvW8Q9bk93FCAkAEhkY4Vu5",
                              const uint256& hash = STAKE_TX)
{
    TransactionRecord record(hash, 1764086400);
    record.type = TransactionRecord::Generated;
    record.status.generated_type = type;
    record.vout = vout;
    record.credit = credit;
    // As the wallet stores it: a send's debit is negative.
    record.debit = debit;
    record.address = address;
    return record;
}

TransactionRecord ClaimRequest(CAmount credit, CAmount debit)
{
    TransactionRecord record(OTHER_TX, 1764000000);
    record.type = TransactionRecord::MRC;
    record.credit = credit;
    record.debit = debit;
    return record;
}

//! A split resolver keyed by (txid, vout), so a test can hand two outputs of
//! one transaction different answers - which no amount-keyed lookup could.
struct FeeTable
{
    std::map<unsigned int, MrcHistoryRowFees> by_vout;

    std::optional<MrcHistoryRowFees> operator()(const uint256& txid, unsigned int vout) const
    {
        if (txid != STAKE_TX) {
            return std::nullopt;
        }

        const auto found = by_vout.find(vout);
        return found == by_vout.end() ? std::nullopt : std::optional(found->second);
    }
};

} // namespace

void MrcHistoryRowsTests::received_row_carries_the_credit_and_the_claim_split()
{
    // Mainnet stake 4,139,741 (tx e30255bc...): the claim paid 8,433.87602335
    // out of a research subsidy of 10,126.5397274; the fee of 1,692.66370405
    // divided 1,354.13096324 to the Foundation and 338.53274081 to the staker
    // (getblock's mrc_* fields for this tx's claim).
    const CAmount payout = 843387602335; // satoshis (COIN = 1e8)
    const std::vector<TransactionRecord> records{
        StakeOutput(3, GRC::MinedType::MRC_RCV, /* credit */ payout, /* debit */ 0)};

    FeeTable fees;
    fees.by_vout[3] = MrcHistoryRowFees{135413096324, 33853274081, 843387602335};
    const std::vector<MrcHistoryRow> rows = BuildMrcHistoryRows(records, fees);

    QCOMPARE(rows.size(), size_t{1});
    QVERIFY(rows[0].kind == MrcHistoryRowKind::Received);
    QVERIFY(rows[0].txid == STAKE_TX);
    QCOMPARE(rows[0].vout, 3u);
    QCOMPARE(rows[0].headline, payout);
    QVERIFY(rows[0].fees.has_value());
    QCOMPARE(rows[0].fees->foundation_fees, CAmount(135413096324));
    QCOMPARE(rows[0].fees->staker_fees, CAmount(33853274081));
    QCOMPARE(rows[0].fees->net_paid_to_researchers, payout);
}

void MrcHistoryRowsTests::paid_row_headlines_the_staker_share_of_its_own_claim()
{
    const std::vector<TransactionRecord> records{
        StakeOutput(4, GRC::MinedType::MRC_SEND, /* credit */ 0, /* debit */ -843387602335,
                    "SVLheMBT7yCvJrHG7WmwW8ZnNMDPtuJ89H")};

    FeeTable fees;
    fees.by_vout[4] = MrcHistoryRowFees{135413096324, 33853274081, 843387602335};
    const std::vector<MrcHistoryRow> rows = BuildMrcHistoryRows(records, fees);

    QCOMPARE(rows.size(), size_t{1});
    QVERIFY(rows[0].kind == MrcHistoryRowKind::Paid);
    // The headline is the MRC money the stake earned: this claim's staker
    // share, never the payout that left the wallet and never the whole stake.
    QCOMPARE(rows[0].headline, CAmount(33853274081));
    QVERIFY(rows[0].headline_known);
}

void MrcHistoryRowsTests::unresolved_split_renders_unresolved_not_wrong()
{
    const std::vector<TransactionRecord> records{
        StakeOutput(4, GRC::MinedType::MRC_SEND, 0, -843387602335, "SVLheMBT7yCvJrHG7WmwW8ZnNMDPtuJ89H")};

    const std::vector<MrcHistoryRow> rows = BuildMrcHistoryRows(records, FeeTable{});

    QCOMPARE(rows.size(), size_t{1});
    QVERIFY(rows[0].kind == MrcHistoryRowKind::Paid);
    QVERIFY(!rows[0].fees.has_value());
    // No headline can be claimed from a split that has not resolved: the
    // value is a flagged placeholder, and the page renders it as N/A like
    // the fee lines - never a stake or payout figure dressed up as one.
    QCOMPARE(rows[0].headline, CAmount(0));
    QVERIFY(!rows[0].headline_known);
}

void MrcHistoryRowsTests::two_claims_of_one_block_with_equal_payouts_keep_their_own_splits()
{
    // Two claims of one block paying the same 8,433.87602335 net, from
    // different fees: 1,692.66370405 (this wallet's stake won one slot) and
    // 3,385.32740810 (the other's). An amount-keyed lookup cannot tell them
    // apart; (txid, vout) can.
    const std::vector<TransactionRecord> records{
        StakeOutput(4, GRC::MinedType::MRC_RCV, 843387602335, 0, "SXXk3WgvKEaTvW8Q9bk93FCAkAEhkY4Vu5"),
        StakeOutput(5, GRC::MinedType::MRC_RCV, 843387602335, 0, "SA7n5n2X7ZGnuPXGeyM3XWwR2Uq25u22iE"),
    };

    FeeTable fees;
    fees.by_vout[4] = MrcHistoryRowFees{135413096324, 33853274081, 843387602335};
    fees.by_vout[5] = MrcHistoryRowFees{270826192648, 67706548162, 843387602335};
    const std::vector<MrcHistoryRow> rows = BuildMrcHistoryRows(records, fees);

    QCOMPARE(rows.size(), size_t{2});
    QCOMPARE(rows[0].vout, 4u);
    QCOMPARE(rows[1].vout, 5u);
    QVERIFY(rows[0].fees.has_value());
    QVERIFY(rows[1].fees.has_value());
    // Each wallet sees only its own claim's fee lines - the page shows these
    // rows to two different wallets of the same block.
    QCOMPARE(rows[0].fees->staker_fees, CAmount(33853274081));
    QCOMPARE(rows[1].fees->staker_fees, CAmount(67706548162));
    QCOMPARE(rows[0].fees->foundation_fees, CAmount(135413096324));
    QCOMPARE(rows[1].fees->foundation_fees, CAmount(270826192648));
}

void MrcHistoryRowsTests::a_selfpaid_claim_yields_one_received_row()
{
    // The staker is the researcher: the wallet records the one output as a
    // send and a receive. The receive is the truth of what it kept.
    const std::vector<TransactionRecord> records{
        StakeOutput(3, GRC::MinedType::MRC_RCV, 843387602335, 0),
        StakeOutput(3, GRC::MinedType::MRC_SEND, 0, -843387602335),
    };

    FeeTable fees;
    fees.by_vout[3] = MrcHistoryRowFees{135413096324, 33853274081, 843387602335};
    const std::vector<MrcHistoryRow> rows = BuildMrcHistoryRows(records, fees);

    QCOMPARE(rows.size(), size_t{1});
    QVERIFY(rows[0].kind == MrcHistoryRowKind::Received);
    QCOMPARE(rows[0].headline, CAmount(843387602335));
}

void MrcHistoryRowsTests::ordinary_stake_outputs_and_other_records_are_not_rows()
{
    std::vector<TransactionRecord> records{
        StakeOutput(1, GRC::MinedType::UNKNOWN, 5 * COIN, 0),
        StakeOutput(2, GRC::MinedType::UNKNOWN, 2 * COIN, 0),
    };

    TransactionRecord sent(STAKE_TX, 1764086400);
    sent.type = TransactionRecord::SendToOther;
    sent.debit = -COIN;
    records.push_back(sent);

    const std::vector<MrcHistoryRow> rows = BuildMrcHistoryRows(records, FeeTable{});
    QVERIFY(rows.empty());
}

void MrcHistoryRowsTests::claim_request_row_carries_the_records_net()
{
    const std::vector<TransactionRecord> records{ClaimRequest(/* credit */ 10 * COIN,
                                                              /* debit */ -COIN)};

    const std::vector<MrcHistoryRow> rows = BuildMrcHistoryRows(records, FeeTable{});

    QCOMPARE(rows.size(), size_t{1});
    QVERIFY(rows[0].kind == MrcHistoryRowKind::ClaimRequest);
    QCOMPARE(rows[0].headline, 9 * COIN);
    // A claim request pays no split yet: no fee lines on this kind of row.
    QVERIFY(!rows[0].fees.has_value());
}
