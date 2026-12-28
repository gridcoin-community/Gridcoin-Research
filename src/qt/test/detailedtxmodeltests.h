// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_DETAILEDTXMODELTESTS_H
#define BITCOIN_QT_TEST_DETAILEDTXMODELTESTS_H

#include <QObject>
#include <QTest>

//! DetailedTxModel's window reads when the node connection is lost, over a
//! transaction source that can throw what a call across IPC throws then, and
//! what TransactionView's actions do after such a read.
class DetailedTxModelTests : public QObject
{
    Q_OBJECT

private slots:
    void lostConnectionInAWindowReadIsKeptIn();
    void lostConnectionInTheTimersReadIsKeptIn();
    void lostConnectionLeavesTheClipboard_data();
    void lostConnectionLeavesTheClipboard();
    void lostConnectionOpensNoDialog_data();
    void lostConnectionOpensNoDialog();
    void lostConnectionAfterAnInsertOpensNoDialog();
    void rejectedReadsDoNotStopTheAction();
    void cachedRowIsCopiedWithoutARead();
    void anotherExceptionIsPassedOn();
};

#endif // BITCOIN_QT_TEST_DETAILEDTXMODELTESTS_H
