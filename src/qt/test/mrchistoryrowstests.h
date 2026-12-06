// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_MRCHISTORYROWSTESTS_H
#define BITCOIN_QT_TEST_MRCHISTORYROWSTESTS_H

#include <QObject>
#include <QTest>

//! The MRC History rail's row view model: pure grouping of the wallet's MRC
//! records into rows, keyed by (txid, vout) so each row's fee split is the
//! claim that paid it - never another claim of the same block, never an
//! amount that two claims can share.
class MrcHistoryRowsTests : public QObject
{
    Q_OBJECT

private slots:
    void received_row_carries_the_credit_and_the_claim_split();
    void paid_row_headlines_the_staker_share_of_its_own_claim();
    void unresolved_split_renders_unresolved_not_wrong();
    void two_claims_of_one_block_with_equal_payouts_keep_their_own_splits();
    void a_selfpaid_claim_yields_one_received_row();
    void ordinary_stake_outputs_and_other_records_are_not_rows();
    void claim_request_row_carries_the_records_net();
};

#endif // BITCOIN_QT_TEST_MRCHISTORYROWSTESTS_H
